###########################################################################
#                                                                         #
# Copyright 2026 INTERSEC SA                                              #
#                                                                         #
# Licensed under the Apache License, Version 2.0 (the "License");         #
# you may not use this file except in compliance with the License.        #
# You may obtain a copy of the License at                                 #
#                                                                         #
#     http://www.apache.org/licenses/LICENSE-2.0                          #
#                                                                         #
# Unless required by applicable law or agreed to in writing, software     #
# distributed under the License is distributed on an "AS IS" BASIS,       #
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.#
# See the License for the specific language governing permissions and     #
# limitations under the License.                                          #
#                                                                         #
###########################################################################

"""
Contains the code needed for rust compilation.
"""

from __future__ import annotations

import json
import os
import os.path as osp
import stat
import subprocess
import tomllib
from collections.abc import Callable
from typing import (
    TYPE_CHECKING,
    Any,
    TypeVar,
)

from waflib import Context, Errors, Logs, Node, Task, TaskGen, Utils
from waflib.Build import BuildContext, CleanContext
from waflib.Configure import ConfigurationContext
from waflib.Tools.ccroot import (
    USELIB_VARS,
    link_task as waflib_link_task,
    stlink_task as waflib_stlink_task,
)

# Add type hinting for TaskGen decorators
if TYPE_CHECKING:
    from typing_extensions import override

    T = TypeVar('T')

    def task_gen_decorator(*args: str) -> Callable[[T], T]: ...

    task_gen_feature = task_gen_decorator
    task_gen_before_method = task_gen_decorator
    task_gen_after_method = task_gen_decorator
    task_gen_extension = task_gen_decorator
else:
    # `typing_extensions` isn't installed in the waf bootstrap environment
    # that loads this tool, and `@override` is a type-checker-only hint, so
    # fall back to a no-op passthrough at runtime.
    def override(meth):
        return meth

    task_gen_feature = TaskGen.feature
    task_gen_before_method = TaskGen.before_method
    task_gen_after_method = TaskGen.after_method
    task_gen_extension = TaskGen.extension


# Copy USELIB_VARS for `cprogram` and `cshlib` to be used by `rust` task gens
USELIB_VARS['rust'] = {
    'LIB',
    'STLIB',
    'LIBPATH',
    'STLIBPATH',
    'LINKFLAGS',
    'RPATH',
    'LINKDEPS',
    'FRAMEWORK',
    'FRAMEWORKPATH',
    'ARCH',
    'LDFLAGS',
}

PROFILE_TO_SANITIZER = {
    'asan': 'address',
    'tsan': 'thread',
}


# {{{ helpers


def remove_in_list_no_err(list_: list[str], value: str) -> None:
    try:
        list_.remove(value)
    except ValueError:
        pass


# }}}
# {{{ dependencies workspace hack


def get_libcommon_node(ctx: BuildContext) -> Node:
    """Get the lib-common path node."""
    file_realpath = osp.realpath(__file__)
    file_node = ctx.root.make_node(file_realpath)
    return file_node.parent.parent.parent


def generate_deps_workspace_hack_cargo_toml(ctx: BuildContext) -> None:
    """
    Generate the deps-workspace-hack/Cargo.toml from the workspace
    dependencies.

    In order to avoid compiling the same dependencies crate with some
    feature differences because of dependency hierarchy, use a crate
    `deps-workspace-hack` that list all the workspace dependencies and is
    always used when running `cargo build` by waf.

    This does not mean that in the result compilation binaries there will be
    all the dependencies of the workspace. Only the dependencies of the
    crate are still used for a given crate. But the dependencies will use
    all the features specified in the workspaces.
    """
    # Read the manifest root Cargo.toml
    libcommon_node = get_libcommon_node(ctx)
    deps_workspace_hack_node = libcommon_node.make_node(
        'rust/deps-workspace-hack'
    )
    manifest_node = ctx.srcnode.make_node('Cargo.toml')

    with open(manifest_node.abspath(), 'rb') as f:
        manifest_content_val = tomllib.load(f)

    # Extract the dependencies
    dependencies = manifest_content_val['workspace']['dependencies']
    dependencies_names = dependencies.keys()
    dependencies_names_str = '\n'.join(
        f'{dep_name}.workspace = true' for dep_name in dependencies_names
    )

    # Read the template
    cargo_tpl_node = deps_workspace_hack_node.make_node('Cargo.toml.tpl')
    cargo_tpl_content = cargo_tpl_node.read()

    cargo_new_content = cargo_tpl_content

    # Replace header
    new_header = """
# THIS FILE IS AUTOGENERATED DO NOT MODIFY DIRECTLY

""".lstrip()
    package_idx = cargo_new_content.find('[package]')
    cargo_new_content = new_header + cargo_new_content[package_idx:]

    # Add dependency names
    cargo_new_content = cargo_new_content.replace(
        '$WORKSPACE_DEPS', dependencies_names_str
    )

    # Write the new content
    cargo_path = deps_workspace_hack_node.make_node('Cargo.toml')
    cargo_path.write(cargo_new_content)


# }}}
# {{{ task gen modifier


class TaskGenModifierRust:
    """
    Class when trying to duplicate the Rust dependencies task gen.

    It implements `backend.BaseTaskGenModifier`.
    """

    @staticmethod
    def has_tg_rust_target(
        ctx: BuildContext,
        tgen: TaskGen,
        kind: str,
    ) -> bool:
        cargo_pkg_name = getattr(tgen, 'cargo_package', tgen.name)
        pkg_metadata = ctx.cargo_packages.get(cargo_pkg_name)
        if pkg_metadata is None:
            # Not a rust target
            return False

        return any(
            kind in cargo_target['kind']
            for cargo_target in pkg_metadata['targets']
        )

    @staticmethod
    def is_tg_stlib(ctx: BuildContext, tgen: TaskGen) -> bool:
        return TaskGenModifierRust.has_tg_rust_target(ctx, tgen, 'staticlib')

    @staticmethod
    def is_tg_shlib(ctx: BuildContext, tgen: TaskGen) -> bool:
        return TaskGenModifierRust.has_tg_rust_target(ctx, tgen, 'cdylib')

    @staticmethod
    def is_tg_fuzzing_exe(ctx: BuildContext, tgen: TaskGen) -> bool:
        return False


# }}}
# {{{ rust feature


class CargoBuildBase(Task.Task):  # type: ignore[misc]
    always_run = True
    color = 'PINK'
    # Cargo locks its build directory: two `cargo build` commands never run
    # at the same time. So run one cargo task at a time, and let it build all
    # the tasks that it can, see `cargo_batch()`.
    semaphore = Task.TaskSemaphore(1)
    # Set once a `cargo build` command has built the package of the task.
    cargo_built = False

    @classmethod
    def keyword(cls: type[CargoBuildBase]) -> str:
        return 'Cargo'

    @override
    def __str__(self) -> str:
        ctx = self.generator.bld
        pkg_dir_node = ctx.root.make_node(self.env.PKG_DIR)
        res: str = pkg_dir_node.path_from(ctx.srcnode)
        if self.env.PKG_PROFILE_SUFFIX:
            res += f' ({self.env.PKG_PROFILE_SUFFIX})'
        return res

    def run(self) -> int:
        if not self.cargo_built:
            batch = self.cargo_batch()
            for tsk in batch:
                tsk.make_waf_build_env()
            self.run_cargo([tsk.env.PKG_NAME for tsk in batch])
            for tsk in batch:
                tsk.cargo_built = True
        self.make_hardlinks()
        return 0

    def cargo_batch(self) -> list[CargoBuildBase]:
        """
        The tasks that one `cargo build` command builds: this one, and each
        task of the same group and the same cargo profile that waits only
        for tasks that are done or in the batch.

        Cargo builds the packages of the batch in the order of their
        dependencies, and their `links` key orders their build scripts,
        see `WafBuild::build()`.
        """
        ctx = self.generator.bld
        # `get_group_idx()` walks every task generator of the build: call it
        # once, not once for each cargo task.
        group = ctx.groups[ctx.get_group_idx(self.generator)]
        group_tgens = {id(tg) for tg in group}
        batch = [self]
        candidates = [
            tsk
            for tsk in ctx.cargo_tasks
            if tsk is not self
            and not tsk.cargo_built
            and tsk.hasrun == Task.NOT_RUN
            and tsk.env.CARGO_PROFILE == self.env.CARGO_PROFILE
            and tsk.env.USE_PIC == self.env.USE_PIC
            and id(tsk.generator) in group_tgens
        ]

        # Add the tasks whose dependencies are done or in the batch, until
        # no task is left to add. The set makes each lookup in the batch
        # cheap: `run_after` holds the link task of each C dependency.
        in_batch = {self}
        added = True
        while added:
            added = False
            for tsk in candidates:
                if tsk in in_batch:
                    continue
                if all(
                    dep.hasrun in {Task.SUCCESS, Task.SKIPPED}
                    or dep in in_batch
                    for dep in tsk.run_after
                ):
                    batch.append(tsk)
                    in_batch.add(tsk)
                    added = True

        return batch

    def make_waf_build_env(self) -> None:
        tg = self.generator
        ctx = tg.bld

        cargo_package = ctx.cargo_packages[self.env.PKG_NAME]

        incpaths = Utils.to_list(self.env.INCPATHS)
        cargo_includes = [
            incdir
            if osp.isabs(incdir)
            else ctx.srcnode.make_node(incdir).abspath()
            for incdir in incpaths
        ]

        cflags = Utils.to_list(self.env.CFLAGS)
        cargo_cflags = [x for x in cflags if not x.startswith('-D')]

        defines = [x for x in cflags if x.startswith('-D')]
        cargo_defines = sorted({x.removeprefix('-D') for x in defines})

        dep_stlibs = []
        for use_stlib in tg.tmp_use_sorted:  # Result of sorted use libs
            dep_tg = ctx.get_tgen_by_name(use_stlib)
            link_task = getattr(dep_tg, 'link_task', None)
            if link_task is None or not link_task.outputs:
                continue
            dep_stlibs.append(link_task.outputs[0].abspath())

        cargo_libs = Utils.to_list(self.env.STLIB) + Utils.to_list(
            self.env.LIB
        )
        # The lib paths are relative to the project root because waf runs the
        # link commands from there (see `register_get_cwd()`), but cargo runs
        # rustc from the cargo workspace root, which may be another directory.
        # So make them absolute.
        libpaths = Utils.to_list(self.env.STLIBPATH) + Utils.to_list(
            self.env.LIBPATH
        )
        cargo_libpaths = [osp.abspath(libpath) for libpath in libpaths]
        cargo_rerun_libs = sorted(dep_stlibs)
        cargo_link_args = Utils.to_list(self.env.LDFLAGS).copy()

        waf_env_content = {
            'includes': cargo_includes,
            'defines': cargo_defines,
            'cflags': cargo_cflags,
            'libs': cargo_libs,
            'libpaths': cargo_libpaths,
            'link_args': cargo_link_args,
            'rerun_libs': cargo_rerun_libs,
            'cc': self.env.CC[0],
            'libclang_dir': self.env.RPATH_clang[0],
            'clang': self.env.CLANG[0],
            'local_recursive_dependencies': (
                cargo_package['local_recursive_dependencies']
            ),
        }

        cargo_build_dir = self.generator.path.make_node(
            '.waf-cargo-build' + self.env.PKG_PROFILE_SUFFIX
        )
        cargo_build_dir.mkdir()
        waf_build_env_file = cargo_build_dir.make_node('waf_build_env.json')

        if waf_build_env_file.exists():
            # If the file already exists and the content has not changed, do
            # not rewrite the file to avoid recompiling the cargo package
            old_content = waf_build_env_file.read_json()
            if waf_env_content == old_content:
                return

            waf_build_env_file.chmod(stat.S_IWUSR)
            waf_build_env_file.delete(evict=False)

        waf_build_env_file.write_json(waf_env_content)
        waf_build_env_file.chmod(stat.S_IRUSR | stat.S_IRGRP | stat.S_IROTH)

    def run_cargo(self, pkg_names: list[str]) -> None:
        # Note: `cargo build` is run even for packages that do not produce any
        # output handled by waf (pure Rust libraries). Building them here is
        # not needed for the link, but it generates their bindings: a package
        # blocks the items already generated by its dependencies (see
        # `waf-cargo-build`). This costs nothing: the produced rlib is reused
        # by the packages depending on it.
        cmd_env = dict(os.environ)

        cargo_exec_cmd = [
            self.env.CARGO[0],
        ]

        # When using a sanitizer, we need to:
        # - Set 'RUSTC_BOOTSTRAP' to use unstable features on stable Rust.
        #   See https://doc.rust-lang.org/beta/unstable-book/compiler-environment-variables/RUSTC_BOOTSTRAP.html#rustc_bootstrap
        # - Set the environment variable 'RUSTFLAGS' and 'RUSTDOCFLAGS' to
        #   '-Zsanitizer={sanitizer}'.
        # - Build the standard Rust library itself with '-Z build-std'.
        # - Set the explicit target to the rust host triple.
        if self.env.USE_SANITIZER and not self.env.USE_PIC:
            sanitizer = self.env.SANITIZER
            old_rustflags = os.environ.get('RUSTFLAGS', '')
            old_rustdocflags = os.environ.get('RUSTDOCFLAGS', '')
            cmd_env['RUSTC_BOOTSTRAP'] = '1'
            cmd_env['RUSTFLAGS'] = f'-Zsanitizer={sanitizer} {old_rustflags}'
            cmd_env['RUSTDOCFLAGS'] = (
                f'-Zsanitizer={sanitizer} {old_rustdocflags}'
            )

        cargo_exec_cmd += [
            'build',
        ]

        # See comment above.
        if self.env.USE_SANITIZER and not self.env.USE_PIC:
            # See
            # https://github.com/rust-lang/wg-cargo-std-aware/issues/56#issuecomment-2750778380
            # for panic-abort strategy.
            cargo_exec_cmd += [
                '-Zbuild-std=panic_abort,std',
                '--target',
                self.env.RUST_HOST_TRIPLE,
            ]

        cargo_exec_cmd += [
            '--profile',
            self.env.CARGO_PROFILE,
            '--package',
            'deps-workspace-hack',
        ]
        for pkg_name in pkg_names:
            cargo_exec_cmd += ['--package', pkg_name]

        # Run cargo in verbose mode if waf is run in verbose mode.
        if Logs.verbose > 0:
            cargo_exec_cmd.append('-' + 'v' * Logs.verbose)

        if (
            self.exec_command(
                cargo_exec_cmd, stdout=None, stderr=None, env=cmd_env
            )
            != 0
        ):
            raise Errors.WafError('unable to run cargo')

    def make_hardlinks(self) -> None:
        """
        Hard link the files produced by cargo to the expected output files
        """
        for waf_out, cargo_out in self.env.PKG_HARDLINKS:
            try:
                os.remove(waf_out.abspath())
            except FileNotFoundError:
                pass
            os.link(cargo_out.abspath(), waf_out.abspath())


class CargoBuildLinkTask(CargoBuildBase, waflib_link_task):  # type: ignore[misc]
    """Class for building a shared library, binaries or rust libraries"""


class CargoBuildStlinkTask(CargoBuildBase, waflib_stlink_task):  # type: ignore[misc]
    """Class for building a static library"""


@task_gen_feature('rust')
@task_gen_before_method('process_use')
def rust_create_task(self: TaskGen) -> None:
    ctx = self.bld

    cargo_packages = getattr(ctx, 'cargo_packages', None)
    if cargo_packages is None:
        # We are not really in the build stage, do nothing.
        return

    # Get the waf target name
    waf_target_name = self.name

    # Get the cargo package name to use
    cargo_pkg_name = getattr(self, 'cargo_package', waf_target_name)

    # Get the cargo package corresponding to the waf target
    pkg_metadata = cargo_packages.get(cargo_pkg_name)
    if pkg_metadata is None:
        ctx.fatal(
            f'waf target `{cargo_pkg_name}` does not correspond to a '
            'cargo package'
        )

    # Get manifest path and package dir
    manifest_path = pkg_metadata['manifest_path']
    package_dir = osp.dirname(manifest_path)

    use_pic = self.name.endswith('.pic')

    # Generate the profile variables depending on 'pic' use.
    target_profile_suffix: str = ''
    if use_pic:
        target_profile_suffix = '-pic'
    cargo_profile = ctx.env.CARGO_PROFILE + target_profile_suffix

    # Special case for debug + pic.
    # In that case, the 'non-pic' build dir is 'debug' (like the waf profile),
    # but the 'pic' build dir is 'dev-pic' (cargo profile + '-pic')
    cargo_build_dir: str = self.env.CARGO_BUILD_DIR
    if use_pic and ctx.env.PROFILE == 'debug':
        cargo_build_dir = osp.join(osp.dirname(cargo_build_dir), 'dev')

    # Special case for sanitizers + not pic.
    # In that case, the target build is located in a sub directory named after
    # the target triple passed to cargo.
    if not use_pic and ctx.env.USE_SANITIZER:
        profile_dir = osp.basename(cargo_build_dir)
        target_dir = osp.dirname(cargo_build_dir)
        cargo_build_dir = osp.join(
            target_dir, ctx.env.RUST_HOST_TRIPLE, profile_dir
        )

    cargo_bld_name = cargo_build_dir + target_profile_suffix
    cargo_bld_dir = ctx.srcnode.make_node(cargo_bld_name)

    # Build the list of outputs and hardlinks for the task
    outputs: list[Node] = []
    hardlinks: list[tuple[str, str]] = []
    task_kind = 'CargoBuildLinkTask'

    # For each cargo target, get the task to create and populate the outputs
    # and hardlinks
    for cargo_target in pkg_metadata['targets']:
        cargo_target_name = cargo_target['name']
        kinds = cargo_target['kind']

        # Add the rust libs compiled as a static lib
        if 'staticlib' in kinds:
            cargo_target_output_name = (
                ctx.env.cstlib_PATTERN % cargo_target_name
            )
            cargo_output = cargo_bld_dir.make_node(cargo_target_output_name)

            waf_target_output_name = ctx.env.cstlib_PATTERN % waf_target_name

            # Hard-link the rust static lib to waf build directory
            waf_relative_src_path = self.path.path_from(ctx.srcnode)
            waf_output_dir = ctx.bldnode.make_node(waf_relative_src_path)
            waf_output_dir.mkdir()
            waf_output = waf_output_dir.make_node(waf_target_output_name)

            outputs.extend([waf_output, cargo_output])
            hardlinks.append((waf_output, cargo_output))

            task_kind = 'CargoBuildStlinkTask'

        # Add the rust libs compiled as a shared lib
        if 'cdylib' in kinds:
            cargo_target_output_name = (
                ctx.env.cshlib_PATTERN % cargo_target_name
            )
            cargo_output = cargo_bld_dir.make_node(cargo_target_output_name)

            waf_target_output_name = ctx.env.cshlib_PATTERN % waf_target_name
            if not getattr(self, 'keep_lib_prefix', False):
                # Remove the lib prefix unless specified otherwise
                assert waf_target_output_name.startswith('lib')
                waf_target_output_name = waf_target_output_name[len('lib') :]
            waf_output = self.path.make_node(waf_target_output_name)

            outputs.extend([waf_output, cargo_output])
            hardlinks.append((waf_output, cargo_output))

        # Add the rust bin
        if 'bin' in kinds:
            # Use the same target output name for bin as there can be multiple
            # bins in a Cargo package.
            target_output_name = ctx.env.cprogram_PATTERN % cargo_target_name

            cargo_output = cargo_bld_dir.make_node(target_output_name)
            waf_output = self.path.make_node(target_output_name)

            outputs.extend([waf_output, cargo_output])
            hardlinks.append((waf_output, cargo_output))

        # Ignore rust lib, rlib, dylib and proc-macro

    # `link_task` is required for use lib links in waf.
    self.link_task = self.rust_task = tsk = self.create_task(
        task_kind, [ctx.root.make_node(manifest_path)], outputs
    )
    tsk.env.CARGO_PROFILE = cargo_profile
    tsk.env.PKG_DIR = package_dir
    tsk.env.PKG_NAME = cargo_pkg_name
    tsk.env.PKG_HARDLINKS = hardlinks
    tsk.env.PKG_PROFILE_SUFFIX = target_profile_suffix
    tsk.env.USE_PIC = use_pic
    ctx.cargo_tasks.append(tsk)


@task_gen_feature('rust')
@task_gen_after_method('process_use')
def rust_add_dep_task(self: TaskGen) -> None:
    """
    Add task dependencies between rust task gen even if the waf rust task gen
    does not produce an output.
    """
    ctx = self.bld

    # Get the link task
    link_task = getattr(self, 'link_task', None)
    if link_task is None:
        # We are not really in the build stage, do nothing.
        return

    if not link_task.outputs:
        # If the task do not produce any output (rust lib), delete `link_task`
        # to avoid a waf exception later on with some invalid ouputs.
        del self.link_task

    rust_task = self.rust_task

    for use_stlib in self.tmp_use_sorted:  # Result of sorted use libs
        dep_tg = ctx.get_tgen_by_name(use_stlib)
        dep_rust_task = getattr(dep_tg, 'rust_task', None)
        if dep_rust_task is None:
            # Not a rust task generator
            continue

        self.rust_task.set_run_after(dep_rust_task)

        # If the rust task dependencies does not have any outputs, it is a
        # pure cargo target, do nothing more
        if not dep_rust_task.outputs:
            continue

        # The rust dependencies need to be linked by cargo and not by waf.
        # So remove them from STLIB and LIB in the task env.
        dep_target_name = dep_tg.target
        dep_output = dep_rust_task.outputs[0]
        dep_output_dir_path = dep_output.parent.srcpath()

        remove_in_list_no_err(rust_task.env.STLIB, dep_target_name)
        remove_in_list_no_err(rust_task.env.LIB, dep_target_name)

        remove_in_list_no_err(rust_task.env.STLIBPATH, dep_output_dir_path)
        remove_in_list_no_err(rust_task.env.LIBPATH, dep_output_dir_path)


# }}}
# {{{ configure


def get_rust_host_triple(ctx: ConfigurationContext) -> str:
    """Get the target triple rustc builds for by default."""
    ctx.start_msg('Checking for rust host triple')

    out = ctx.cmd_and_log(ctx.env.RUSTC + ['-vV'])
    for line in out.splitlines():
        if line.startswith('host:'):
            triple = line.split(':', 1)[1].strip()
            ctx.end_msg(triple)
            return triple

    ctx.end_msg('not found', color='RED')
    ctx.fatal('unable to read the host triple from `rustc -vV`')
    return ''  # Dummy return


def sanitizer_add_toolchain(ctx: ConfigurationContext) -> None:
    if not ctx.env.USE_SANITIZER:
        # Nothing to do
        return

    # Add the rust sources to be able to compile it when using sanitizer and
    # '-Zbuild-std=panic_abort,std'.
    ctx.exec_command(
        ctx.env.RUSTUP
        + [
            'component',
            'add',
            'rust-src',
        ],
        stdout=None,
        stderr=None,
    )


def configure(ctx: ConfigurationContext) -> None:
    generate_deps_workspace_hack_cargo_toml(ctx)

    # Under ASDF, ~/.cargo/bin can come first in the PATH: its rustup proxies
    # run the default rustup toolchain, not the version pinned for ASDF.
    path_list = None
    if ctx.env.TOOL_MANAGER == 'asdf':
        path_list = [ctx.env.ASDF_SHIMS]
    ctx.find_program('cargo', var='CARGO', path_list=path_list)
    ctx.find_program('rustup', var='RUSTUP', path_list=path_list)
    ctx.find_program('rustc', var='RUSTC', path_list=path_list)

    ctx.env.RUST_HOST_TRIPLE = get_rust_host_triple(ctx)

    if ctx.exec_command(
        ctx.env.CARGO + ['tree', '--quiet', '--locked'],
        stdout=subprocess.DEVNULL,
        stderr=None,
    ):
        ctx.fatal(
            'Cargo.lock is not up-to-date.\n'
            'Use `cargo generate-lockfile` to sync it.'
        )

    waf_profile = ctx.env.PROFILE
    ctx.env.CARGO_PROFILE = 'dev' if waf_profile == 'debug' else waf_profile

    cargo_target_dir = waf_profile
    ctx.env.CARGO_BUILD_DIR = osp.join('.cargo', 'target', cargo_target_dir)

    if ctx.env.USE_SANITIZER:
        ctx.env.SANITIZER = PROFILE_TO_SANITIZER[waf_profile]

    sanitizer_add_toolchain(ctx)


# }}}
# {{{ build


def rust_set_features(tgen: TaskGen, feats: list[str]) -> None:
    # Required for STLIB dependencies
    if 'use' not in feats:
        feats.append('use')

    # Required for USELIB flags dependencies
    if 'uselib' not in feats:
        feats.append('uselib')

    # Required for INCPATHS variable
    if 'includes' not in feats:
        feats.append('includes')

    tgen.features = feats


def rust_resolve_local_recursive_dependencies(
    ctx: BuildContext,
    cargo_package: dict[str, Any],
) -> dict[str, str]:
    local_recursive_dependencies: dict[str, str] | None = cargo_package.get(
        'local_recursive_dependencies'
    )
    if local_recursive_dependencies is not None:
        return local_recursive_dependencies

    local_recursive_dependencies = {}
    for dep in cargo_package['dependencies']:
        dep_path = dep.get('path')
        if dep_path is None:
            # Not a local dependency
            continue

        dep_name = dep['name']

        # Add the local dependency
        local_recursive_dependencies[dep_name] = dep_path

        dep_package = ctx.cargo_packages.get(dep_name)
        if dep_package is None:
            # Not a real dependency?
            raise AssertionError
            continue

        # Also add their dependencies recursively
        local_recursive_dependencies.update(
            rust_resolve_local_recursive_dependencies(ctx, dep_package),
        )

    cargo_package['local_recursive_dependencies'] = (
        local_recursive_dependencies
    )
    return local_recursive_dependencies


def rust_resolve_all_local_recursive_dependencies(ctx: BuildContext) -> None:
    for cargo_package in ctx.cargo_packages.values():
        rust_resolve_local_recursive_dependencies(ctx, cargo_package)


def rust_pre_build(ctx: BuildContext) -> None:
    generate_deps_workspace_hack_cargo_toml(ctx)

    ctx.cargo_tasks = []

    # Read the packages from the cargo metadata for the workspace.
    cargo_metadata_json = ctx.cmd_and_log(
        ctx.env.CARGO + ['metadata', '--format-version', '1'],
        quiet=Context.STDOUT,
    )
    cargo_metadata = json.loads(cargo_metadata_json)
    ctx.cargo_packages = {
        pkg['name']: pkg for pkg in cargo_metadata['packages']
    }
    rust_resolve_all_local_recursive_dependencies(ctx)

    for tgen in ctx.get_all_task_gen():
        feats = Utils.to_list(getattr(tgen, 'features', []))
        if 'rust' in feats:
            rust_set_features(tgen, feats)


def cargo_clean(ctx: CleanContext) -> None:
    """Perform `cargo clean` on `waf clean`"""
    Logs.info('Waf: running `cargo clean`')
    ctx.exec_command(ctx.env.CARGO + ['clean'], stdout=None, stderr=None)


def build(ctx: BuildContext) -> None:
    # CleanContext is a subclass of BuildContext, and build() is called on
    # `waf clean` but without running the compilation tasks, and do an
    # internal clean instead.
    # Run the command now as we cannot actually run it later.
    if isinstance(ctx, CleanContext):
        cargo_clean(ctx)
        return

    ctx.register_task_gen_modifier(ctx, TaskGenModifierRust)

    ctx.add_pre_fun(rust_pre_build)


# }}}
