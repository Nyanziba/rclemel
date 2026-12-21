"""colcon build and test for `<build_type>emela</build_type>` packages."""

from __future__ import annotations

import os
import shutil
import tomllib
from pathlib import Path

from colcon_core.environment import create_environment_hooks, create_environment_scripts
from colcon_core.event.test import TestFailure
from colcon_core.logging import colcon_logger
from colcon_core.plugin_system import satisfies_version
from colcon_core.shell import create_environment_hook, get_command_environment
from colcon_core.task import TaskExtensionPoint, create_file, install, run

from . import pome

logger = colcon_logger.getChild(__name__)


def emela_binary() -> str:
    return os.environ.get("EMELA") or shutil.which("emela") or str(Path.home() / ".emela/bin/emela")


class _EmelaTask(TaskExtensionPoint):
    def __init__(self):
        super().__init__()
        satisfies_version(TaskExtensionPoint.EXTENSION_POINT_VERSION, "^1.0")

    def stage_dir(self) -> Path:
        return Path(self.context.args.build_base) / "pome"

    async def prepare(self, task: str) -> dict[str, str] | None:
        """Generates the interface Pomes, stages the Pome and installs its dependencies. Returns
        the environment for emela, or None after logging the error."""
        try:
            env = await self.native_env(task)
        except (pome.PomeError, OSError, KeyError, tomllib.TOMLDecodeError) as e:
            logger.error(f"{self.context.pkg.name}: {type(e).__name__}: {e}")
            return None
        return None if await self.emela(env, "pome", "install") else env

    async def native_env(self, task: str) -> dict[str, str]:
        args, pkg = self.context.args, self.context.pkg
        env = dict(await get_command_environment(task, args.build_base, self.context.dependencies))
        prefixes = [Path(p) for p in env.get("AMENT_PREFIX_PATH", "").split(os.pathsep) if p]
        deps = {str(d) for category in pkg.dependencies.values() for d in category}
        out = Path(args.build_base) / "interfaces"
        plan = pome.plan(deps, prefixes, out, env)
        pome.stage(Path(args.path), self.stage_dir(), plan, fresh_lock=task == "build")
        if plan.rclemel:
            env["EMELA_CC_ARGS"] = pome.cc_args(plan.rclemel, prefixes)
        return env

    async def emela(self, env: dict[str, str], *cmd: str) -> int:
        completed = await run(self.context, [emela_binary(), *cmd], cwd=str(self.stage_dir()), env=env)
        return completed.returncode


class EmelaBuildTask(_EmelaTask):
    """Build a package with package.xml and Pome.toml: stage its Pome with the ROS dependencies,
    build `src/main.emel` natively against rcl, and install it as `lib/<pkg>/<pkg>`."""

    async def build(self):
        args, pkg = self.context.args, self.context.pkg
        env = await self.prepare("build")
        if env is None:
            return 1
        exe = Path(args.install_base) / "lib" / pkg.name / pkg.name
        exe.unlink(missing_ok=True)
        if (Path(args.path) / "src/main.emel").is_file():
            rc = await self.emela(env, "build", "--target", "native")
            if rc:
                return rc
            exe.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(self.stage_dir() / "target/emela/native/main", exe)
        create_file(args, f"share/ament_index/resource_index/packages/{pkg.name}")
        install(args, "package.xml", f"share/{pkg.name}/package.xml")
        hooks = create_environment_hooks(args.install_base, pkg.name)
        hooks += create_environment_hook(
            "ament_prefix_path", Path(args.install_base), pkg.name, "AMENT_PREFIX_PATH", "",
            mode="prepend")
        create_environment_scripts(pkg, args, default_hooks=hooks)
        return 0


class EmelaTestTask(_EmelaTask):
    """Run `emela test --target native` on the staged Pome. A failure is a TestFailure, which
    `colcon test --return-code-on-test-failure` turns into exit 1."""

    async def test(self):
        env = await self.prepare("test")
        if env is None:
            return 1
        if await self.emela(env, "test", "--target", "native"):
            self.context.put_event_into_queue(TestFailure(self.context.pkg.name))
        return 0
