# colcon-emela

colcon builds and tests ROS packages written in Emela. A package has a `package.xml` with
`<build_type>emela</build_type>` and a `Pome.toml`.

```xml
<depend>rclemel</depend>
<depend>std_msgs</depend>
<export>
  <build_type>emela</build_type>
</export>
```

```emela
import Rclemela.Rcl.{Events, Node, Publisher, Rcl}
import StdMsgs.{StringMsg}
```

## Install

Install it in the Python environment that runs colcon. On Debian, use a venv that sees the system
packages, and run colcon through it:

```sh
python3 -m venv --without-pip --system-site-packages ~/colcon-emela-venv
python3 -m pip --python ~/colcon-emela-venv/bin/python install --no-build-isolation ./colcon-emela
~/colcon-emela-venv/bin/python -m colcon build
```

## What it does

`colcon build` stages the Pome in `build/<pkg>/pome/` and leaves the package's own `Pome.toml`
unchanged.

1. For each `package.xml` dependency with a `rosidl_interfaces` resource, it runs the
   `rosidl_generator_emela` that the installed rclemel ships, with `--layout pomes`, into
   `build/<pkg>/interfaces/`. The output is the dependency closure.
2. The staged `Pome.toml` is the package's own, plus three sections:
   - `[dependencies]`: the `package.xml` dependencies only, because Emela imports only direct
     dependencies.
   - `[replace]`: every generated Pome and every installed Emela package. Emela applies
     `[replace]` only from the Pome it builds, so the `[replace]` lines inside a generated Pome do
     not reach the package.
   - `[external] allow`: the installed Emela packages, so rclemel can call its C shim.
3. If `src/main.emel` exists, it builds natively with the C flags that rclemel's
   `tools/cc_args.sh` prints, which `run.sh` also uses, and installs `lib/<pkg>/<pkg>`.
   `ros2 run <pkg> <pkg>` then starts it.

An installed Emela package registers the `emela_packages` ament resource. Its content is the Pome
directory relative to the prefix, for example `share/rclemel/emela`.

`colcon test` runs `emela test --target native` on the staged Pome. A failure counts as a test
failure, so `--return-code-on-test-failure` makes colcon exit 1.

## Limits

- The executable name is the package name, and there is one executable per package.
- The plugin does not resolve the dependencies of an installed Emela package other than rclemel.
  Only rclemel registers `emela_packages` now.

## Check

`colcon-emela/e2e.sh [workdir]` makes a workspace with rclemel and a talker that depends on
`std_msgs`. It runs `colcon build`, `ros2 run` with `ros2 topic echo`, and `colcon test` with a
passing and then a failing test. `ROS_DOMAIN_ID` is 78 by default.
