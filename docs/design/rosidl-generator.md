# rosidl_generator_emela

Design for issue #5. Naming and module rules come from `rationale.md`, section
"Phases 3 and 4". This note freezes the Shape A decisions before implementation.

## Problem

Message types were written by hand, one or two per file. Parameters, actions and
logging need `rcl_interfaces`, `action_msgs` and their dependencies, which are
too many types to write by hand. The generator must keep every existing call
site (`StringMsg(data:)`, `Twist(linear:, angular:)`, `AddTwoIntsRequest(a:, b:)`),
keep `Message` as it is, and avoid the Emela 0.29.1 compiler bugs listed under
Unverified checks.

## Usage

```sh
tools/gen_interfaces.sh            # needs ROS 2 sourced; rewrites src/<pkg>.emel and test/golden_test.emel
tools/gen_interfaces.sh --check    # writes nothing; exits 1 when a committed file is stale
```

The package list in `tools/gen_interfaces.sh` is the only list. Dependencies such
as `builtin_interfaces` and `unique_identifier_msgs` come from the closure.

```emela
import RclInterfaces.{LOG_WARN, Log, ParameterDescriptor, default_parameter_descriptor}

speed = ParameterDescriptor(name: "speed", read_only: True, ..default_parameter_descriptor())
loud = entry.level >= LOG_WARN
```

## Architecture (Shape A)

One Pome (`github.com/Nyanziba/rclemela`) owns `Rcl.Interface`, `Rcl.Cdr`, the
shim, and the generated message modules used in-repo. The generator is Python on
`rosidl_parser`, the parser ROS itself uses for `.idl` files. An IDL parser in
Emela would duplicate rosidl's loader, `@default` and `@verbatim` handling, and
constant expressions. colcon-emela (issue #6) needs Python anyway.

### Pipeline

```
AMENT_PREFIX_PATH + .idl
        |
        v
   ament.py          # ROS index, parse_idl_file, dependency closure
        |
        v
   ir.py             # frozen PackageIR / TypeIR / FieldIR / ConstIR
        |
        +----> binding.py   # pure tables and mapping functions
        |
        +----> render.py    # emits Emela (modules or pomes layout)
        |
        +----> golden.py    # emits test/golden_test.emel from rclpy (Phase 3)
```

`ir.py` is the frozen boundary. `ament.py` is the only module that touches ROS.
`binding.py` and `render.py` take IR only. A later renderer for issue #46
(`arb_t(rng)`) plugs in beside `render.py` without touching IDL loading or name
resolution.

- `ament.py` owns the `rosidl_interfaces` resource, `parse_idl_file`, and the
  dependency closure in topological order with name tie-breaks. It fails fast on
  a missing dep or an unsupported IDL construct.
- `binding.py` owns every ROS-to-Emela decision, as tables (`PRIMITIVES`,
  `PRELUDE_NAMES`, `KEYWORDS`) and pure functions (names, field types, codec
  calls, literals, defaults).
- `render.py` arranges those strings into a module. It makes no mapping
  decisions.
- `golden.py` writes golden tests from rclpy.

Output is deterministic: packages in dependency order, types sorted by ROS name,
no timestamps. A file is written only when its text changes.

### Layouts

rclemela's own tests and examples cannot depend on a generated Pome, because
that Pome depends on rclemela for `Rcl.Cdr`, and `emela pome install` rejects the
cycle. So there are two layouts behind one parameter. They differ only in the
import prefix and whether a `Pome.toml` is emitted.

- `modules` writes `src/<pkg>.emel`, so `src/std_msgs.emel` is the module
  `StdMsgs`. rclemela uses it. Imports are `Rcl.Cdr` / `Rcl.Interface`.
- `pomes` writes `<out>/<pkg>/Pome.toml` and `src/lib.emel`, with
  `module = "StdMsgs"`, for downstream Pomes and colcon-emela. Imports are
  `Rclemela.Rcl.Cdr` / `Rclemela.Rcl.Interface`.

The module body is otherwise identical.

### Why not Shape B

Shape B would split a pure `rclemela_cdr` Pome and make every ROS package a Pome
that depends on it, so in-repo and downstream share one layout and one import
path. That restructures the repo into a multi-Pome workspace, rewrites
`Pome.toml`, `run.sh` and `verify.sh`, and conflicts with every open PR that
imports `Rcl.Cdr` / `Rcl.Interface`. The dual-layout difference in `render.py` is
one configurable import prefix plus optional `Pome.toml` emission. Shape B is
deferred; if multi-Pome ergonomics become necessary for issue #6, Shape A's
`pomes` layout is already the migration path.

## Rcl.Cdr surface

`src/rcl/cdr.emel` stays pure Emela (float bit-casts remain `uses {}` helpers in
`cdr_float.c` / `cdr_float.mjs`). Little-endian XCDR1 only (`00 01 00 00`);
alignment offsets count from byte 4.

### uint32 reconciliation with PR #60

Emela 0.29.1 `Int` is 32-bit signed. PR #60 (`feat/dynamic-types`) adds
`read_u32 -> Int64` with the comment that a uint32 needs more than Int's 32
bits, and `Rcl.Value` consumes that Int64. Generated message fields keep the
existing mapping: `uint8`..`uint32` are `Int` (same bits; values above the signed
range read as negative). Codecs for those fields use `write_i32` / `read_i32`.
`read_u32` stays `-> Int64` for `Rcl.Value`. One `Rcl.Cdr` serves both.

### Primitives

| Op | Notes |
|---|---|
| `write_bool` / `read_bool` | 1 byte |
| `write_i8` / `read_i8` | `read_i8` sign-extends; distinct from `read_u8` |
| `write_u8` / `read_u8` | low 8 bits as `Int` |
| `write_i16` / `read_i16` | align 2; `read_i16` sign-extends |
| `write_u16` / `read_u16` | align 2; low 16 bits as `Int` |
| `write_i32` / `read_i32` | align 4; also the path for generated `uint32` fields |
| `write_i64` / `read_i64` | align 8 |
| `read_u32` | `-> Int64`; PR #60 / `Rcl.Value` only |
| `write_u64` / `read_u64` | same bits as i64; field type `Int64` |
| `write_f32` / `read_f32`, `write_f64` / `read_f64` | via `uses {}` helpers |
| `write_string` / `read_string` | uint32 length including NUL, UTF-8, NUL |
| `write_bounded_string` / `read_bounded_string` | same wire; encode panics / decode fails when over `max` (UTF-8 code units). Needed as element codecs for `string<=N[M]` |
| `write_wstring` / `read_wstring` | XCDR1 UTF-16LE; uint32 byte-length prefix. Exact NUL / length convention locked by rclpy golden tests (see Unverified checks) |
| `write_bounded_wstring` / `read_bounded_wstring` | same wire with a bound check |
| `write_bytes_extent` / `read_bytes_extent` | see Extent below |
| `write_list` / `read_list` | take `Extent` and an element codec function |

### Extent, Struct, encode/decode

```emela
pub enum Extent {
  Unbounded
  AtMost(max: Int)
  Exactly(len: Int)
}

pub trait Struct {
  fn write_fields(self, w: Writer) -> Writer
  fn read_fields(r: Reader) -> (Self, Reader) fails CdrError
}

pub fn encode[T: Struct](v: T) -> Bytes
pub fn decode[T: Struct](cdr: Bytes) -> T fails CdrError
```

`Extent` decides the length prefix on the wire:

- `Exactly(n)`: fixed array. No 4-byte length prefix. `uint8[16]` (`UUID.uuid`)
  is `write_bytes_extent` / `read_bytes_extent` with `Exactly(16)`.
- `Unbounded` and `AtMost(n)`: sequence. uint32 length, then elements.
  `uint8[]` / `uint8[<=N]` use the length-prefixed path.

Raw `write_bytes` / `read_bytes` (PR #60) stay as unaligned helpers. Generated
codecs call the extent variants so fixed and variable byte fields cannot be
confused.

`read_list` and `read_bytes_extent` for sequences check the count against the
bytes left before allocating. A count over a bound, a wrong fixed size, or a
malformed string fails with `CdrError`. Encode has no `fails`, so a value that
breaks a bound panics. rclcpp and rclpy also refuse such a message rather than
truncate it.

## Generated code

Each message type produces:

1. `pub type T(fields) derive Eq, Show`. A type whose only member is rosidl's
   injected `structure_needs_at_least_one_member` becomes `pub enum T { T }`.
   The dummy byte stays on the wire.
2. `pub const T_NAME: Ty = literal` for each constant.
3. `impl T: Interface.Message`, whose bodies call `Cdr.encode(self)` and
   `Cdr.decode(cdr)`.
4. `impl T: Cdr.Struct` with `write_fields` and `read_fields`, one line per
   member.
5. `pub fn default_t() -> T`, from `@default` values and zeros elsewhere.

`Cdr.Struct` writes a nested type in place, so a parent never repeats a child's
layout, and no per-type codec functions are public.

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

Two ROS names that map to one Emela name stop the generator with an error.
Nothing is renamed silently.

### Defaults (`default_t`)

`pub fn default_t() -> T` builds one value. A field with `@default` uses that
literal; every other field uses the zero for its type.

| Field kind | Zero / default rendering |
|---|---|
| `bool` | `False` |
| integer primitives | `0` or `0i64` |
| `float32` / `float64` | `0.0`; `@default` may be `nan`, `inf`, `-inf` (rendered as Emela float literals the Prelude accepts) |
| `string` / `wstring` | `""`; `@default` is an Emela string literal with escapes |
| `Bytes` (`uint8[]`, `uint8[<=N]`, `uint8[N]`) | empty `Bytes` or `Bytes` of the listed octets / zeros to length `N` |
| `List[T]` unbounded or bounded | `[]`, or a list literal from `@default` |
| fixed `T[N]` without `@default` | `List` of `N` element zeros |
| nested message | `default_<child>()` |

Array `@default` such as `int32[3] x 1 2 3` becomes a list literal. Nested
defaults compose: a parent calls `default_child()` for each nested field that
has no explicit `@default` of its own.

### `.action` expansion

An action `pkg/action/Name` expands to these generated types (underscores
dropped in Emela names). Each gets `Message`, `Cdr.Struct`, and `default_*`.

| ROS type | Role |
|---|---|
| `pkg/action/Name_Goal` | goal fields |
| `pkg/action/Name_Result` | result fields |
| `pkg/action/Name_Feedback` | feedback fields |
| `pkg/action/Name_SendGoal_Request` | `unique_identifier_msgs/UUID` + goal |
| `pkg/action/Name_SendGoal_Response` | accepted + stamp |
| `pkg/action/Name_GetResult_Request` | goal id |
| `pkg/action/Name_GetResult_Response` | status + result |
| `pkg/action/Name_FeedbackMessage` | goal id + feedback |

Service and action `_Event` types are skipped, so packages do not pull in
`service_msgs`. `rcl_shim.c` already resolves action sub-messages by
`pkg/kind/name` (`typesupport_symbol`); issue #10 adds the action client API on
top of these types.

## Unverified checks

To be verified on Emela 0.29.1 during Phase 1 / Phase 2, not assumed:

1. Single-variant `pub enum T { T } derive Eq, Show` compiles and runs on both
   `--target js` and `--target native` (empty messages).
2. Cross-module `impl T: Cdr.Struct` dispatch on the native target, and build
   stability for a module the size of `rcl_interfaces`.
3. Exact `wstring` wire bytes under ROS 2 Lyrical / Fast DDS 3.6.3, locked by
   rclpy golden tests (byte-length prefix, UTF-16LE, whether a trailing NUL is
   included).

## Implementation plan

### Phase 1: `Rcl.Cdr` foundation

No ROS required. Extend `src/rcl/cdr.emel` with `Extent`, `Cdr.Struct`,
`encode` / `decode`, the missing primitives (`i8`, `u8` reader, `i16`, `u16`,
`u32` as Int64, extent bytes, bounded string, wstring, list with remaining-bytes
pre-check). Unit tests in `test/codec_test.emel` cover alignment, sign-extension,
bounds errors, truncation, and wstring on both `--target js` and
`--target native`.

### Phase 2: generator core + replace the four hand-written files

Implement `tools/rosidl_generator_emela/{ir,ament,binding,render}.py` and
`tools/gen_interfaces.sh [--check]`. Generate `std_msgs`, `geometry_msgs`,
`example_interfaces`, `turtlesim_msgs`, plus transitive deps
(`builtin_interfaces`, and whatever the closure needs for those four). Zero
regressions at existing call sites (`StringMsg`, `Twist`, `Vector3`,
`AddTwoIntsRequest` / `Response`, `Pose`). Full `verify.sh` stays green.

### Phase 3: downstream packages, golden tests, pomes, CI

Generate `rcl_interfaces`, `rosgraph_msgs`, `lifecycle_msgs`, `diagnostic_msgs`
(and their closures), unblocking issues #7, #8, #10, #11, #14, #34.
`golden.py` emits `test/golden_test.emel` from rclpy serialized bytes: every
generated type, constants, defaults, bounded sequences and strings, fixed
`uint8[16]` UUID, empty messages, `wstring`, and action sub-types. Smoke-test
`--layout pomes` as a standalone Pome build. Wire
`tools/gen_interfaces.sh --check` into CI (with issue #54).

## Synthesis decision

Two candidates were sketched for the codec shape. The base is candidate A: the
`Cdr.Struct` trait, the `Extent` lists, and the tables in `binding.py`.
Candidate B described each type once, with a bidirectional `traverse` over an
in/out cursor, so the two directions could not drift. It lost because the
generator already emits both directions from one member list, and B needs a
model value on every decode and more generic code on the native target. From B:
a count is checked against the bytes left before the list is built, a sample of
every generated type goes into the golden tests, and `Uuid` / `UInt8Msg` naming.
Both candidates skip service `_Event` types.

Separately, Shape A (single Pome, dual layout, frozen `ir.py`) beats Shape B
(split `rclemela_cdr`) for issue #5: see Architecture above.
`Rcl.Value.of_message` / `to_message` (PR #60) already bridge generated types
through `Message.encode` / `decode`, so issue #40 needs no extra generator
boilerplate.

## Tradeoffs accepted

- We accept that a `uint32` or `uint64` above the signed range reads as
  negative in generated fields, in exchange for `Int` fields where the values
  fit (`Time.nanosec`). `read_u32 -> Int64` remains for `Rcl.Value`. The move
  to `UInt` / `UInt64` is one table row once Emela stabilizes them.
- We accept a panic on encode for a value that breaks a bound, in exchange for
  keeping `Message.encode(self) -> Bytes`.
- We accept long constant names (`PARAMETER_TYPE_PARAMETER_BOOL`) in exchange
  for names that never change when a package gains a type.
- We accept committed generated files, in exchange for builds and tests that
  need no ROS.
- We accept no service or action `_Event` types, in exchange for packages that
  do not depend on `service_msgs`.
- We accept two layouts that differ only in import prefix and `Pome.toml`
  emission, in exchange for not splitting the repo into a multi-Pome workspace
  now.

## Alternatives considered

- **Per-type public codec functions** (`StdMsgs.write_header`). These add two
  public names per type and a second way to encode.
- **Fully unrolled codecs**, as the hand-written `Twist` did. Every parent
  would repeat its children's layout across packages.
- **Opaque bounded types.** Every construction would need to handle a failure.
- **Standalone Pomes only.** Impossible in-repo because of the dependency cycle.
- **Split `rclemela_cdr` (Shape B).** One layout everywhere, at the cost of a
  repo-wide multi-Pome split and conflicts with open PRs. Deferred.
- **Generate from TypeDescription JSON instead of `.idl`.** Ruled out: JSON
  lacks IDL constants required by `rcl_interfaces/Log`, `ParameterType`,
  `lifecycle_msgs`, and others.
