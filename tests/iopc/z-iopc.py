#!/usr/bin/env python3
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
from __future__ import annotations

import json
import os
import re
import subprocess
import tempfile
from typing import Any, cast

import zpycore as z

SELF_PATH = os.path.dirname(__file__)
TEST_PATH = os.path.join(SELF_PATH, 'testsuite')
IOPC = os.path.join(SELF_PATH, '../../src/iopc/iopc')


@z.ZGroup
class IopcTest(z.TestCase):
    # {{{ Helpers

    def run_iopc(
        self,
        iop: str,
        expect_pass: bool,
        errors: str | list[str] | None,
        lang: str = '',
        class_id_range: str = '',
        additional_args: str | None = None,
    ) -> None:
        iopc_args = [IOPC, os.path.join(TEST_PATH, iop)]

        # in case of expected success if no language is specified
        # the success must be for all the languages
        if expect_pass and not lang:
            lang = 'C,json'

        # specific language(s)
        if lang:
            iopc_args.append('-l' + lang)
        else:
            iopc_args.append('-lc')

        if class_id_range:
            iopc_args.extend(('--class-id-range', class_id_range))

        iopc_args.append('--Wextra')

        if additional_args:
            iopc_args.extend(additional_args)

        with subprocess.Popen(iopc_args, stderr=subprocess.PIPE) as iopc_p:
            self.assertIsNotNone(iopc_p)
            output = iopc_p.communicate()[1]

            context = f'when executing {" ".join(iopc_args)}'

            if expect_pass:
                self.assertEqual(
                    iopc_p.returncode,
                    0,
                    f'unexpected failure ({iopc_p.returncode:d}) '
                    f'on {iop} {context}: {output!r}',
                )
            else:
                self.assertEqual(
                    iopc_p.returncode,
                    255,
                    f'unexpected return ({iopc_p.returncode:d}) '
                    f'on {iop} {context}: {output!r}',
                )

        if errors:
            if isinstance(errors, str):
                errors = [errors]
            for error in errors:
                output_str = output.decode('utf8')
                self.assertTrue(
                    output_str.find(error) >= 0,
                    f'did not find {error!r} in {output_str!r} {context}',
                )
        else:
            self.assertTrue(
                len(output) == 0, f'unexpected output: {output!r}'
            )

    def run_iopc_pass(
        self, iop: str, lang: str = '', class_id_range: str = ''
    ) -> None:
        self.run_iopc(iop, True, None, lang, class_id_range)

    # compilation will fail
    def run_iopc_fail(
        self,
        iop: str,
        errors: str | list[str],
        lang: str = '',
        class_id_range: str = '',
    ) -> None:
        self.run_iopc(iop, False, errors, lang, class_id_range)

    @staticmethod
    def get_iop_json(iop: str) -> dict[str, Any]:
        with open(os.path.join(TEST_PATH, iop + '.json'), 'r') as f:
            return cast(dict[str, Any], json.load(f))

    def run_gcc(self, iop: str, expect_pass: bool = True) -> None:
        iop_c = iop + '.c'
        gcc_args = [
            'gcc',
            '-c',
            '-o',
            '/dev/null',
            '-std=gnu99',
            '-O',
            '-Wall',
            '-Werror',
            '-Wextra',
            '-Wno-error=deprecated-declarations',
            '-Wchar-subscripts',
            '-Wshadow',
            '-Wwrite-strings',
            '-Wsign-compare',
            '-Wunused',
            '-Wno-unused-parameter',
            '-Wuninitialized',
            '-Winit-self',
            '-Wpointer-arith',
            '-Wredundant-decls',
            '-Wformat-nonliteral',
            '-Wno-format-y2k',
            '-Wmissing-format-attribute',
            '-Wstrict-prototypes',
            '-Wmissing-prototypes',
            '-Wmissing-declarations',
            '-Wnested-externs',
            '-Wno-format-zero-length',
            '-Wno-uninitialized',
            '-D_GNU_SOURCE',
            '-I' + os.path.join(SELF_PATH, '../../src/compat'),
            '-I' + os.path.join(SELF_PATH, '../../'),
            os.path.join(TEST_PATH, iop_c),
        ]

        with subprocess.Popen(gcc_args, stderr=subprocess.PIPE) as gcc_p:
            self.assertIsNotNone(gcc_p)
            _, err = gcc_p.communicate()

            if expect_pass:
                self.assertEqual(
                    gcc_p.returncode,
                    0,
                    f'unexpected failure ({gcc_p.returncode:d}) on {iop_c} '
                    f'when executing:\n{" ".join(gcc_args)}:\n{err!r}',
                )
            else:
                self.assertNotEqual(gcc_p.returncode, 0)

    def check_file(
        self, file_name: str, string_list: list[str], wanted: bool = True
    ) -> None:
        with open(os.path.join(TEST_PATH, file_name), 'r') as f:
            content = f.read()

        for s in string_list:
            if wanted:
                self.assertTrue(
                    content.find(s) >= 0,
                    f'did not find {s!r} in {file_name!r}',
                )
            else:
                self.assertTrue(
                    content.find(s) < 0, f'found {s!r} in {file_name!r}'
                )

    @staticmethod
    def read_gen_c(path: str) -> str:
        """
        Read a generated C file with the architecture guard normalized.

        Same reason as in check_ref(): the guard names the architecture iopc
        ran on, so a reference file generated on one never matches on another.
        """
        with open(path, 'r') as f:
            return re.sub(
                r'#ifndef __(?:x86_64|i386|aarch64)__\n'
                r'#  warning "(.*) assumed (?:x86_64|i386|aarch64)'
                r' alignments"\n',
                r'#ifndef __ARCH__\n#  warning "\1 assumed ARCH alignments"\n',
                f.read(),
            )

    def check_ref(self, pkg: str, lang: str) -> None:
        gen_file = pkg + '.iop.' + lang
        ref_file = pkg + '.ref.' + lang
        # Uncomment these lines to update the ref files after changing iopc
        # output
        # import shutil
        # shutil.copyfile(gen_file, ref_file)

        # The generated files name the architecture iopc ran on, so the
        # reference files, which were generated on one, never match on
        # another: ignore that guard. Everything else is identical, the IOP
        # descriptors have the same layout on x86-64 and aarch64.
        ignore_arch_guard = [
            '-I',
            r'^#ifndef __\(x86_64\|i386\|aarch64\)__$',
            '-I',
            r'^#  warning ".* assumed \(x86_64\|i386\|aarch64\) alignments"$',
        ]

        self.assertEqual(
            subprocess.call(
                ['diff', '-u', *ignore_arch_guard, gen_file, ref_file]
            ),
            0,
        )

    def check_ref_pystub(self, pkg: str) -> None:
        # The pystub backend writes `<pkg>__iop.pyi`, not `<pkg>.iop.<lang>`.
        gen_file = pkg + '__iop.pyi'
        ref_file = pkg + '.ref.pyi'
        # Uncomment these lines to update the ref files after changing iopc
        # output
        # import shutil
        # shutil.copyfile(gen_file, ref_file)
        self.assertEqual(
            subprocess.call(['diff', '-u', gen_file, ref_file]), 0
        )

    def check_code_gen_lang(
        self, pkg_name: str, pkg_path: str, lang: str
    ) -> None:
        # First delete the generated files
        if 'C' in lang:
            subprocess.call(['rm', '-f', pkg_path + '.iop.c'])
            subprocess.call(['rm', '-f', pkg_path + '.iop.h'])
            subprocess.call(['rm', '-f', pkg_path + '-t.iop.h'])
            subprocess.call(['rm', '-f', pkg_path + '-tdef.iop.h'])
        if 'json' in lang:
            subprocess.call(['rm', '-f', pkg_path + '.iop.json'])
        if 'typescript' in lang:
            subprocess.call(['rm', '-f', pkg_path + '.iop.ts'])
        if 'pystub' in lang:
            subprocess.call(['rm', '-f', pkg_path + '__iop.pyi'])

        # Run iopc
        self.run_iopc_pass(pkg_name + '.iop', lang)

        # Check generated files against reference files
        if 'C' in lang:
            self.check_ref(pkg_path, 'c')
            self.check_ref(pkg_path, 'h')
            self.check_ref(pkg_path + '-t', 'h')
            self.check_ref(pkg_path + '-tdef', 'h')
        if 'json' in lang:
            self.check_ref(pkg_path, 'json')
        if 'typescript' in lang:
            self.check_ref(pkg_path, 'ts')
        if 'pystub' in lang:
            self.check_ref_pystub(pkg_path)

    def check_code_gen_all_langs(self, pkg_name: str) -> None:
        pkg_path = os.path.join(TEST_PATH, pkg_name)

        # Generated with:
        # langs = ('C', 'json', 'typescript')
        # lang_combs = list(
        #     ','.join(langs_comb_perm_n)
        #     for n in range(len(langs))
        #     for langs_comb_n in itertools.combinations(langs, n+1)
        #     for langs_comb_perm_n in itertools.permutations(langs_comb_n)
        # )
        lang_combs = [
            'C',
            'json',
            'typescript',
            'C,json',
            'json,C',
            'C,typescript',
            'typescript,C',
            'typescript,json',
            'C,typescript,json',
            'typescript,C,json',
            'typescript,json,C',
            'json,typescript',
            'C,json,typescript',
            'json,C,typescript',
            'json,typescript,C',
            # pystub combinations are added by hand: the full permutation
            # set of 4 languages is too large.
            'pystub',
            'C,pystub',
            'pystub,C',
            'json,pystub',
            'pystub,json',
            'C,typescript,json,pystub',
            'pystub,typescript,C,json',
        ]

        # Check the code generation of all lang combinations
        for lang in lang_combs:
            self.check_code_gen_lang(pkg_name, pkg_path, lang)

    @staticmethod
    def write_files(tmpdir: str, files: dict[str, str]) -> None:
        for name, content in files.items():
            path = os.path.join(tmpdir, name)
            os.makedirs(os.path.dirname(path), exist_ok=True)
            with open(path, 'w') as f:
                f.write(content)

    @staticmethod
    def run_iopc_cmd(
        *args: str, cwd: str | None = None, stdin: str = ''
    ) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [os.path.realpath(IOPC)] + list(args),
            cwd=cwd,
            input=stdin,
            capture_output=True,
            text=True,
            check=False,
        )

    def run_iopc_src(
        self,
        src: str,
        errors: str | list[str] | None = None,
        *,
        args: tuple[str, ...] = ('-lc',),
        deps: dict[str, str] | None = None,
        cwd: str | None = None,
    ) -> None:
        """
        Run iopc on an inline source.

        The source is written to `tst.iop` in `cwd`, or in a temporary
        directory, with `deps` (file name to source) next to it. iopc runs in
        this directory on the relative path `tst.iop`.

        If `errors` is given, iopc must fail and print each of them. Else it
        must succeed and print nothing on the error output.
        """
        if cwd is None:
            with tempfile.TemporaryDirectory() as tmpdir:
                self.run_iopc_src(
                    src, errors, args=args, deps=deps, cwd=tmpdir
                )
            return

        self.write_files(cwd, {'tst.iop': src, **(deps or {})})
        res = self.run_iopc_cmd(*args, 'tst.iop', cwd=cwd)

        if errors is None:
            self.assertEqual(res.returncode, 0, res.stderr)
            self.assertEqual(res.stderr, '')
            return

        self.assertEqual(res.returncode, 255, res.stderr)
        for error in [errors] if isinstance(errors, str) else errors:
            self.assertIn(error, res.stderr)

    def run_iopc_json(self, src: str) -> Any:
        with tempfile.TemporaryDirectory() as tmpdir:
            self.run_iopc_src(src, args=('-ljson',), cwd=tmpdir)
            with open(os.path.join(tmpdir, 'tst.iop.json'), 'r') as f:
                return json.load(f)

    # }}}

    # {{{ "Circular" tests

    def test_circular_type_valid(self) -> None:
        f = 'circular_type_valid.iop'
        self.run_iopc_pass(f)
        self.run_gcc(f)

    def test_circular_type_invalid(self) -> None:
        self.run_iopc_fail('circular_type_invalid.iop', 'circular dependency')

    def test_circular_pkg_valid(self) -> None:
        self.run_iopc_pass('pkg_a.iop')
        self.run_iopc_pass('pkg_b.iop')
        self.run_iopc_pass('pkg_c.iop')
        self.run_gcc('pkg_a.iop')
        self.run_gcc('pkg_b.iop')
        self.run_gcc('pkg_c.iop')

    def test_circular_pkg_invalid(self) -> None:
        self.run_iopc_fail('circular_pkg_a.iop', 'circular dependency')
        self.run_iopc_fail('circular_pkg_b.iop', 'circular dependency')
        self.run_iopc_fail('circular_pkg_c.iop', 'circular dependency')

    def test_circular_module_invalid(self) -> None:
        # Each "from:" line names the module that extends another one
        self.run_iopc_fail(
            'circular_module_a.iop',
            [
                'circular dependency',
                (
                    'from: in package circular_module_a, module M, '
                    'needs package circular_module_b'
                ),
                (
                    'from: in package circular_module_b, module N, '
                    'needs package circular_module_a'
                ),
            ],
        )

    # }}}
    # {{{ Enums

    def test_prefix_enum(self) -> None:
        self.run_iopc_pass('enum1.iop')
        f = 'enum2.iop'
        self.run_iopc(f, True, None)
        self.run_gcc(f)

    def test_dup_enum(self) -> None:
        self.run_iopc('enum3.iop', False, 'enum field name `A` is used twice')
        self.run_iopc('enum4.iop', False, 'enum field name `A` is used twice')

    def test_ambiguous_enum(self) -> None:
        self.run_iopc_pass('enum1.iop')
        f = 'enum5.iop'
        self.run_iopc(
            f, True, 'enum field identifier `MY_ENUM_A` is ambiguous'
        )
        self.run_gcc(f)

    def test_deprecated_enum(self) -> None:
        self.run_iopc('enum6.iop', True, None)

    def test_invalid_comma_enum(self) -> None:
        self.run_iopc(
            'enum_invalid_comma.iop', False, '`,` expected on every line'
        )

    # }}}
    # {{{ SNMP

    def test_snmp_struct_obj(self) -> None:
        f = 'snmp_obj.iop'
        self.run_iopc_pass(f)
        self.run_gcc(f)

    def test_snmp_struct_obj_2(self) -> None:
        f = 'snmp_obj2.iop'
        self.run_iopc_pass(f)
        self.run_gcc(f)

    def test_snmp_valid_iface(self) -> None:
        f = 'snmp_valid_iface.iop'
        self.run_iopc_pass(f)
        self.run_gcc(f)

    def test_snmp_valid_iface_params_from_diff_pkg(self) -> None:
        f = 'snmp_valid_params_from_different_pkg.iop'
        self.run_iopc_pass(f)
        self.run_gcc(f)

    def test_snmp_invalid_use_out_throw_snmp_iface(self) -> None:
        self.run_iopc(
            'snmp_invalid_iface1.iop',
            False,
            'snmpIface cannot out and/or throw',
        )

    def test_snmp_invalid_params_from_snmp_iface(self) -> None:
        self.run_iopc(
            'snmp_invalid_iface2.iop',
            False,
            'pkg `snmp_invalid_iface2` does not provide snmpObj '
            '`IncorrectParams` when resolving snmp params of '
            'snmpIface `Notifications`',
        )

    def test_snmp_invalid_several_identic_field_snmp_iface(self) -> None:
        self.run_iopc(
            'snmp_invalid_iface3.iop',
            False,
            'several snmpObjs given by the attribute '
            'snmpParamsFrom have a field with the same name `c`',
        )

    def test_snmp_invalid_type_fields(self) -> None:
        self.run_iopc(
            'snmp_invalid_fields.iop',
            False,
            'only int/string/boolean/enum types are handled for '
            "snmp objects' fields",
        )

    def test_snmp_invalid_brief_field(self) -> None:
        self.run_iopc(
            'snmp_invalid_brief_field.iop',
            False,
            'field `a` needs a brief that would be used as a '
            'description in the generated MIB',
        )

    def test_snmp_invalid_brief_rpc(self) -> None:
        self.run_iopc(
            'snmp_invalid_brief_rpc.iop',
            False,
            'notification `notif` needs a brief that would be used '
            'as a description in the generated MIB',
        )

    def test_snmp_invalid_struct_type_for_field(self) -> None:
        self.run_iopc(
            'snmp_invalid1.iop',
            False,
            'only int/string/boolean/enum types are handled for '
            "snmp objects' fields",
        )

    def test_snmp_invalid_snmp_obj_type_for_field(self) -> None:
        self.run_iopc(
            'snmp_invalid2.iop',
            False,
            'snmp objects cannot be used to define a field type',
        )

    def test_snmp_invalid_index_type(self) -> None:
        self.run_iopc(
            'snmp_invalid_index_type.iop',
            False,
            "a snmp index should be declared with the 'uint' or "
            "'string' type",
        )

    def test_snmp_invalid_index(self) -> None:
        self.run_iopc(
            'snmp_invalid_index.iop',
            False,
            "field 'st1' does not support @snmpIndex attribute",
        )

    def test_snmp_invalid_missing_index(self) -> None:
        self.run_iopc(
            'snmp_invalid_missing_index.iop',
            False,
            'each snmp table must contain at least one field that '
            "has attribute @snmpIndex of type 'uint' or 'string'",
        )

    def test_snmp_invalid_from(self) -> None:
        self.run_iopc(
            'snmp_invalid_from.iop',
            False,
            'error: invalid snmpParamsFrom `Params.`',
        )

    def test_snmp_valid_tbl(self) -> None:
        f = 'snmp_tbl.iop'
        self.run_iopc_pass(f)
        self.run_gcc(f)

    def test_snmp_valid_enum(self) -> None:
        f = 'snmp_valid_enum.iop'
        self.run_iopc_pass(f)
        self.run_gcc(f)

    # }}}
    # {{{ Parsing values

    def test_integer_ext_overflow(self) -> None:
        self.run_iopc('integer_ext_overflow.iop', False, 'integer overflow')

    def test_integer_ext_invalid(self) -> None:
        self.run_iopc(
            'integer_ext_invalid.iop', False, 'invalid integer extension'
        )

    def test_unterminated_string(self) -> None:
        self.run_iopc(
            'string_val_unterminated.iop', False, '6:0:unterminated string'
        )

    def test_unterminated_cstring(self) -> None:
        self.run_iopc(
            'cstring_val_unterminated.iop', False, '6:0:unterminated cstring'
        )

    def test_string_newline(self) -> None:
        # Existing IOP files have strings on several lines. The value of
        # such a string has no newline, but the positions count the line.
        for eol in ('\n', '\r\n'):
            src = f'package tst;\nstruct A {{\n    string s = "a{eol}b";\n'

            with (
                self.subTest(eol=eol),
                tempfile.TemporaryDirectory() as tmpdir,
            ):
                res = subprocess.run(
                    [os.path.abspath(IOPC), '-ljson'],
                    cwd=tmpdir,
                    input=(src + '};\n').encode(),
                    stderr=subprocess.PIPE,
                    check=False,
                )
                self.assertEqual(res.returncode, 0, res.stderr)
                with open(os.path.join(tmpdir, 'tst.iop.json'), 'r') as f:
                    iop_json = json.load(f)
                self.assertEqual(
                    iop_json['objects'][0]['fields']['s']['default'], 'ab'
                )

                res = subprocess.run(
                    [os.path.abspath(IOPC), '-lc'],
                    cwd=tmpdir,
                    input=(src + '    int b = $;\n};\n').encode(),
                    stderr=subprocess.PIPE,
                    check=False,
                )
                self.assertEqual(res.returncode, 255, res.stderr)
                self.assertIn(b'<stdin>:5:13:unexpected char', res.stderr)

    def test_unterminated_comment(self) -> None:
        self.run_iopc(
            'unterminated_comment.iop', False, '6:0:unterminated comment'
        )

    def test_integer_ext_valid(self) -> None:
        b = 'integer_ext_valid'
        self.run_iopc_pass(b + '.iop')
        self.run_gcc(b + '.iop')
        self.check_file(
            b + '-tdef.iop.h',
            [
                'VAL_A = 123,',
                'VAL_B = 83,',
                'VAL_C = 6575,',
                'VAL_D = 102400,',
                'VAL_E = 10240,',
                'VAL_F = 10485760,',
                'VAL_G = -10240,',
                'VAL_H = -2048,',
                'VAL_I = 255,',
                'VAL_O = 0,',
            ],
        )
        self.check_file(
            b + '.iop.c',
            [
                '{ .defval_u64 = 0x8000000000000000 }',
                '{ .defval_u64 = 0xffffffffffffffff }',
                '{ .defval_data = "RST" }',
            ],
        )

    def test_defval(self) -> None:
        tests_invalid = [
            {
                'f': 'defval_bool_invalid.iop',
                's': 'invalid default value on bool field',
            },
            {
                'f': 'defval_double_nonzero.iop',
                's': 'violation of @nonZero constraint',
            },
            {
                'f': 'defval_double_string.iop',
                's': 'string default value on double field',
            },
            {
                'f': 'defval_enum_strict.iop',
                's': 'invalid default value on strict enum field',
            },
            {
                'f': 'defval_int_invalid.iop',
                's': 'invalid default value on integer field',
            },
            {'f': 'defval_int_max.iop', 's': 'violation of @max constraint'},
            {'f': 'defval_int_min.iop', 's': 'violation of @min constraint'},
            {
                'f': 'defval_int_nonzero.iop',
                's': 'violation of @nonZero constraint',
            },
            {
                'f': 'defval_int_unsigned.iop',
                's': 'invalid default value on unsigned integer field',
            },
            {
                'f': 'defval_str_invalid.iop',
                's': 'invalid default value on string field',
            },
            {
                'f': 'defval_str_maxlength.iop',
                's': 'violation of @maxLength constraint',
            },
        ]
        for t in tests_invalid:
            self.run_iopc(t['f'], False, t['s'])

        f = 'defval_valid.iop'
        self.run_iopc(f, True, None)
        self.run_gcc(f)

        # A negative integer literal default on a double field must keep its
        # sign through the int-to-double conversion (regression: -512 used to
        # be read as an unsigned u64, yielding ~2^64).
        with open(os.path.join(TEST_PATH, f + '.c'), 'r') as gen:
            self.assertIn('.defval_d = -5.12', gen.read())

    # }}}
    # {{{ Inheritance

    def test_inheritance_invalid_multiple_inheritance(self) -> None:
        self.run_iopc(
            'inheritance_invalid_multiple_inheritance.iop',
            False,
            'multiple inheritance is not supported',
        )

    def test_inheritance_invalid_types(self) -> None:
        self.run_iopc(
            'inheritance_invalid_types1.iop',
            False,
            '`{` expected, but got `:`',
        )
        self.run_iopc(
            'inheritance_invalid_types2.iop',
            False,
            '`{` expected, but got `:`',
        )
        self.run_iopc(
            'inheritance_invalid_types3.iop',
            False,
            'parent object `Father` is not a class',
        )
        self.run_iopc_fail(
            'inheritance_invalid_types4.iop', 'only classes can be abstrac'
        )

    def test_inheritance_invalid_circular1(self) -> None:
        self.run_iopc(
            'inheritance_invalid_circular1.iop',
            False,
            [
                'circular dependency',
                ('inheritance_invalid_circular1.iop:3:2:  from: class A'),
                'class A inherits from class C2',
                'class C2 inherits from class B',
                'class B inherits from class A',
            ],
        )

    def test_inheritance_invalid_circular2(self) -> None:
        self.run_iopc(
            'inheritance_invalid_circular2_pkg_a.iop',
            False,
            'circular dependency',
        )
        self.run_iopc(
            'inheritance_invalid_circular2_pkg_b.iop',
            False,
            'circular dependency',
        )

    def test_inheritance_invalid_duplicated_fields(self) -> None:
        self.run_iopc(
            'inheritance_invalid_duplicated_fields.iop',
            False,
            'field name `a` is also used in child `C`',
        )

    def test_inheritance_invalid_ids(self) -> None:
        self.run_iopc(
            'inheritance_invalid_id_small.iop',
            False,
            'id is too small (must be >= 0, got -1)',
        )
        self.run_iopc(
            'inheritance_invalid_id_large.iop',
            False,
            'id is too large (must be <= 65535, got 65536)',
        )
        self.run_iopc(
            'inheritance_invalid_id_missing.iop',
            False,
            'integer expected, but got identifier instead',
        )
        self.run_iopc(
            'inheritance_invalid_id_duplicated.iop',
            False,
            '26:10: error: id 3 is also used by class `C1`',
        )

    def test_inheritance_invalid_static(self) -> None:
        self.run_iopc(
            'inheritance_invalid_static_struct.iop',
            False,
            'static keyword is only authorized for class fields',
        )
        self.run_iopc(
            'inheritance_invalid_static_no_default.iop',
            False,
            'static fields of non-abstract classes must have a default value',
        )
        self.run_iopc(
            'inheritance_invalid_static_repeated.iop',
            False,
            'repeated static members are forbidden',
        )
        self.run_iopc(
            'inheritance_invalid_static_optional.iop',
            False,
            'optional static members are forbidden',
        )
        self.run_iopc(
            'inheritance_invalid_static_type_mismatch.iop',
            False,
            'incompatible type for static field `toto`: should be `int`',
        )
        self.run_iopc(
            'inheritance_invalid_static_already_defined.iop',
            False,
            'field `toto` already defined by parent `A`',
        )
        self.run_iopc(
            'inheritance_invalid_static_abstract_not_defined.iop',
            False,
            'error: class `D1` must define a static '
            'field named `withoutDefval`',
        )

    def test_inheritance_class_id_ranges(self) -> None:
        self.run_iopc_fail('', 'invalid class-id-range', class_id_range='10')
        self.run_iopc_fail('', 'invalid class-id-range', class_id_range='-10')
        self.run_iopc_fail(
            '', 'invalid class-id-range', class_id_range='-10-10'
        )
        self.run_iopc_fail(
            '', 'invalid class-id-range', class_id_range='65536-10'
        )
        self.run_iopc_fail(
            '', 'invalid class-id-range', class_id_range='10-9'
        )
        self.run_iopc_fail(
            '', 'invalid class-id-range', class_id_range='10-65536'
        )

        self.run_iopc_pass('inheritance_pkg_b.iop', class_id_range='')
        self.run_iopc_pass('inheritance_pkg_b.iop', class_id_range='10-19')
        self.run_iopc(
            'inheritance_pkg_b.iop',
            False,
            'id is too small (must be >= 11, got 10)',
            class_id_range='11-19',
        )
        self.run_iopc(
            'inheritance_pkg_b.iop',
            False,
            'id is too large (must be <= 18, got 19)',
            class_id_range='10-18',
        )

    def test_inheritance(self) -> None:
        self.run_iopc_pass('inheritance_pkg_a.iop')
        self.run_iopc_pass('inheritance_pkg_b.iop')
        self.run_iopc_pass('inheritance_valid_local_pkg.iop')
        self.run_iopc_pass('inheritance_pkg_a.iop')
        self.run_iopc_pass('inheritance_pkg_b.iop')
        self.run_iopc_pass('inheritance_valid_local_pkg.iop')
        self.run_gcc('inheritance_pkg_a.iop')
        self.run_gcc('inheritance_pkg_b.iop')

        # Check that ClassContainer fields (which are classes) are pointed
        self.check_file(
            'inheritance_pkg_a-t.iop.h',
            string_list=[
                'inheritance_pkg_a__a1__t *nonnull class_container_a1;',
                'inheritance_pkg_a__b1__t *nullable class_container_b1;',
                'inheritance_pkg_a__a2__array_t class_container_a2;',
            ],
        )

        # Check the "same as" feature with inheritance
        self.check_file(
            'inheritance_pkg_b.iop.c',
            wanted=True,
            string_list=[
                'inheritance_pkg_b__a1__desc_fields',
                'inheritance_pkg_b__a2__desc_fields',
                'inheritance_pkg_b__a3__desc_fields',
                'inheritance_pkg_b__a4__desc_fields',
                'inheritance_pkg_b__a5__desc_fields',
                'inheritance_pkg_b__a6__class_s',
                'inheritance_pkg_b__a7__desc_fields',
                'inheritance_pkg_b__a9__desc_fields',
                'inheritance_pkg_b__a10__desc_fields',
                'same as inheritance_pkg_b.A5',
                'same as inheritance_pkg_b.A7',
            ],
        )
        self.check_file(
            'inheritance_pkg_b.iop.c',
            wanted=False,
            string_list=[
                'same as inheritance_pkg_b.A1',
                'same as inheritance_pkg_b.A3',
                'same as inheritance_pkg_b.A9',
                'inheritance_pkg_b__a6__desc_fields',
                'inheritance_pkg_b__a8__desc_fields',
            ],
        )

    def test_inheritance_invalid_local_pkg(self) -> None:
        self.run_iopc(
            'inheritance_invalid_local_pkg.iop',
            False,
            'as the parent class `Local1` of class `NonLocal`'
            ' is `local`, both classes need to be'
            ' in the same package',
        )

    def test_inheritance_tag_static_invalid(self) -> None:
        self.run_iopc(
            'inheritance_tag_static_invalid.iop',
            False,
            'tag is not authorized for static class fields',
        )

    # }}}
    # {{{ Typedef

    @z.ZFlags('redmine_50352', 'redmine_76975')
    def test_typedef_valid(self) -> None:
        f = 'typedef_valid_no_class.iop'
        f1 = 'typedef_valid.iop'
        f2 = 'typedef1.iop'
        f3 = 'typedef2.iop'

        self.run_iopc(f, True, None)
        self.run_iopc(f1, True, None)
        self.run_iopc(f2, True, None)
        self.run_iopc(f3, True, None)

        self.run_gcc(f)
        self.run_gcc(f1)
        self.run_gcc(f2)
        self.run_gcc(f3)

    @z.ZFlags('redmine_50352', 'redmine_76975')
    def test_typedef_invalid(self) -> None:
        self.run_iopc(
            'typedef_invalid_1.iop',
            False,
            'unable to find any pkg providing type `MyStruct`',
        )
        self.run_iopc(
            'typedef_invalid_2.iop',
            False,
            'attribute ctype does not apply to typedefs',
        )
        self.run_iopc(
            'typedef_invalid_3.iop',
            False,
            'attribute pattern does not apply to integer',
        )
        self.run_iopc(
            'typedef_invalid_6.iop',
            False,
            'recursive typedef for type `MyTypedef1` in pkg '
            '`typedef_invalid_6`',
        )
        self.run_iopc(
            'typedef_invalid_7.iop',
            False,
            'cannot declare repeated optional fields',
        )
        self.run_iopc(
            'typedef_invalid_8.iop',
            False,
            'optional members are forbidden in union types',
        )
        self.run_iopc(
            'typedef_invalid_9.iop',
            False,
            'cannot declare repeated optional fields',
        )
        self.run_iopc(
            'typedef_invalid_10.iop',
            False,
            'cannot declare repeated optional fields',
        )
        self.run_iopc(
            'typedef_invalid_11.iop',
            False,
            'repeated members are forbidden in union types',
        )
        # typedef_invalid_12.iop has been removed as we now allow inheritance
        # from a typedef, test made through 'typedef_valid.iop' parsing and
        # compilation
        self.run_iopc(
            'typedef_invalid_13.iop',
            False,
            'attribute minOccurs does not apply to required typedefs',
        )
        self.run_iopc(
            'typedef_invalid_14.iop',
            False,
            'cannot declare repeated optional fields',
        )
        self.run_iopc(
            'typedef_invalid_15.iop',
            False,
            'cannot declare repeated optional fields',
        )
        self.run_iopc(
            'invalid_union_empty.iop',
            False,
            'a union must contain at least one field',
        )

    @z.ZFlags('redmine_8536')
    def test_void_types(self) -> None:
        self.run_iopc_pass('void_in_union.iop', lang='C,json')
        self.run_gcc('void_in_union.iop')

        # void tags have a defined value to make IOP_UNION_SET_V safe
        self.run_iopc_pass('void_in_union.iop', lang='C')
        self.run_gcc('void_in_union_field_def')

        self.run_iopc_pass('void_mandatory_in_struct.iop', lang='C,json')
        self.run_gcc('void_mandatory_in_struct.iop')
        self.run_iopc_pass('void_optional_in_struct.iop', lang='C,json')
        self.run_gcc('void_optional_in_struct.iop')
        self.run_iopc(
            'invalid_void_repeated.iop',
            False,
            'repeated void types are forbidden',
        )
        self.run_iopc(
            'invalid_void_default.iop',
            False,
            'default values are forbidden for void types',
        )

        self.run_iopc_pass('void_opt_rpc_arg.iop', lang='C,json')
        self.run_iopc_pass('void_req_rpc_arg.iop', lang='C,json')
        self.run_iopc_pass('void_private_req_in_struct.iop', lang='C,json')

    # }}}
    # {{{ Attributes

    def test_attrs_valid(self) -> None:
        f = 'attrs_valid.iop'
        self.run_iopc_pass(f)
        self.run_gcc(f)

    def test_attrs_valid_enum_aliases_headers(self) -> None:
        f = 'attrs_valid.iop'
        self.run_iopc_pass(f)
        self.run_gcc('enum_aliases')

    def test_attrs_valid_enum_aliases_json(self) -> None:
        f = 'attrs_valid.iop'
        self.run_iopc_pass(f)
        iop_json = self.get_iop_json(f)
        for obj in iop_json['objects']:
            if obj['fullName'] == 'attrs_valid.MyEnumB':
                self.assertEqual(
                    obj['values']['A'],
                    {'value': 0, 'aliases': ['FOO', 'BAR']},
                )

    def test_attrs_valid_v5(self) -> None:
        f = 'attrs_valid_v5'
        self.run_iopc_pass(f + '.iop', 'C,json')
        self.run_gcc(f + '.iop')
        g = os.path.join(TEST_PATH, f)
        for lang in ['json', 'c']:
            self.check_ref(g, lang)

    def test_attrs_multi_valid(self) -> None:
        f = 'attrs_multi_valid.iop'
        self.run_iopc_pass(f)
        self.run_gcc(f)
        path_base = os.path.join(TEST_PATH, 'attrs_multi_valid.iop.c')
        path_ref = os.path.join(TEST_PATH, 'reference_attrs_multi_valid.c')
        self.assertEqual(
            self.read_gen_c(path_ref), self.read_gen_c(path_base)
        )

    def test_attrs_multi_constraints(self) -> None:
        f = 'attrs_multi_constraints.iop'
        self.run_iopc_pass(f)
        self.run_gcc(f)
        path_base = os.path.join(TEST_PATH, 'attrs_multi_constraints.iop.c')
        path_ref = os.path.join(
            TEST_PATH, 'reference_attrs_multi_constraints.c'
        )
        self.assertEqual(
            self.read_gen_c(path_ref), self.read_gen_c(path_base)
        )

    def test_attrs_invalid_1(self) -> None:
        self.run_iopc(
            'attrs_invalid_1.iop', False, 'incorrect attribute name'
        )

    def test_attrs_invalid_2(self) -> None:
        self.run_iopc(
            'attrs_invalid_2.iop',
            False,
            'attribute ctype does not apply to fields',
        )

    def test_attrs_invalid_3(self) -> None:
        self.run_iopc(
            'attrs_invalid_3.iop',
            False,
            'attribute ctype does not apply to interface',
        )

    def test_attrs_invalid_4(self) -> None:
        self.run_iopc(
            'attrs_invalid_4.iop',
            False,
            'attribute private does not apply to required fields',
        )

    def test_attrs_invalid_5(self) -> None:
        self.run_iopc(
            'attrs_invalid_5.iop',
            False,
            'attribute prefix does not apply to fields',
        )

    def test_attrs_invalid_6(self) -> None:
        self.run_iopc(
            'attrs_invalid_6.iop',
            False,
            'attribute minOccurs does not apply to fields with default value',
        )

    def test_attrs_invalid_7(self) -> None:
        self.run_iopc(
            'attrs_invalid_7.iop',
            False,
            'attribute maxOccurs does not apply to required fields',
        )

    def test_attrs_invalid_8(self) -> None:
        self.run_iopc(
            'attrs_invalid_8.iop', False, 'unknown field c in MyUnion'
        )

    def test_attrs_invalid_9(self) -> None:
        self.run_iopc(
            'attrs_invalid_9.iop', False, 'unknown field c in MyUnion'
        )

    def test_attrs_invalid_10(self) -> None:
        self.run_iopc(
            'attrs_invalid_10.iop',
            False,
            'cannot use both @allow and @disallow on the same field',
        )

    def test_attrs_invalid_11(self) -> None:
        self.run_iopc(
            'attrs_invalid_11.iop', False, 'unknown field c in MyUnion'
        )

    def test_attrs_invalid_12(self) -> None:
        self.run_iopc(
            'attrs_invalid_12.iop', False, 'unknown field c in MyUnion'
        )

    def test_attrs_invalid_13(self) -> None:
        self.run_iopc(
            'attrs_invalid_13.iop', False, 'unknown field C in MyEnum'
        )

    def test_attrs_invalid_14(self) -> None:
        self.run_iopc(
            'attrs_invalid_14.iop', False, 'unknown field C in MyEnum'
        )

    def test_attrs_invalid_15(self) -> None:
        self.run_iopc(
            'attrs_invalid_15.iop',
            False,
            'invalid default value on enum field: 1',
        )

    def test_attrs_invalid_16(self) -> None:
        self.run_iopc(
            'attrs_invalid_16.iop',
            False,
            'invalid default value on enum field: 0',
        )

    def test_attrs_invalid_17(self) -> None:
        f = 'attrs_invalid_17.iop'
        self.run_iopc(
            f, False, 'all static attributes must be declared first'
        )

    def test_attrs_invalid_18(self) -> None:
        f = 'attrs_invalid_18.iop'
        self.run_iopc(
            f, False, 'error: invalid ctype `user_t`: missing __t suffix'
        )

    def test_attrs_invalid_enumval(self) -> None:
        self.run_iopc(
            'attrs_invalid_enumval.iop',
            False,
            'invalid attribute min on enum field',
        )

    def test_attrs_invalid_noreorder(self) -> None:
        self.run_iopc(
            'attrs_invalid_noreorder.iop',
            False,
            'attribute noReorder does not apply to union',
        )

    def test_attrs_invalid_private_struct(self) -> None:
        f = 'attrs_invalid_private_struct.iop'
        self.run_iopc(f, False, 'attribute private does not apply to struct')

    def test_attrs_invalid_private_union(self) -> None:
        f = 'attrs_invalid_private_union.iop'
        self.run_iopc(f, False, 'attribute private does not apply to union')

    def test_attrs_invalid_private_enum(self) -> None:
        f = 'attrs_invalid_private_enum.iop'
        self.run_iopc(f, False, 'attribute private does not apply to enum')

    def test_attrs_valid_enum_strict(self) -> None:
        f = 'attrs_valid_enum_strict.iop'
        self.run_iopc(f, True, 'remove @strict: enums are strict by default')

    def test_defval_enum_non_strict(self) -> None:
        self.run_iopc_pass('defval_enum_non_strict.iop')

    def test_attrs_invalid_enum_strict_non_strict(self) -> None:
        f = 'attrs_invalid_enum_strict_non_strict.iop'
        self.run_iopc(f, False, 'cannot use both @strict and @nonStrict')

    def test_attrs_invalid_enum_alias(self) -> None:
        f = 'attrs_invalid_enum_alias.iop'
        self.run_iopc(f, False, 'enum field alias `ENUM0` is used twice')
        f = 'attrs_invalid_enum_alias2.iop'
        self.run_iopc(f, False, 'enum field name `ENUM1` is used twice')
        f = 'attrs_invalid_enum_alias3.iop'
        self.run_iopc(f, False, 'enum field name `ENUM0` is used twice')

    def test_attrs_invalid_max_1(self) -> None:
        f = 'attrs_invalid_max_1.iop'
        self.run_iopc(
            f,
            False,
            'attribute max is larger than maximum value of '
            'type ubyte (256 > 255)',
        )

    def test_attrs_invalid_max_2(self) -> None:
        f = 'attrs_invalid_max_2.iop'
        self.run_iopc(
            f,
            False,
            'attribute max is larger than maximum value of '
            'type int (2147483648 > 2147483647)',
        )

    def test_attrs_valid_max_1(self) -> None:
        f = 'attrs_valid_max_1.iop'
        self.run_iopc(f, True, '')

    def test_attrs_invalid_min_1(self) -> None:
        f = 'attrs_invalid_min_1.iop'
        self.run_iopc(
            f,
            False,
            'attribute min is lower than minimum value of '
            'type int (-4294967296 < -2147483648)',
        )

    def test_attrs_invalid_min_2(self) -> None:
        f = 'attrs_invalid_min_2.iop'
        self.run_iopc(
            f,
            False,
            'attribute min is larger than maximum value of '
            'type ubyte (256 > 255)',
        )

    def test_attrs_empty_ctype(self) -> None:
        f = 'attrs_empty_ctype.iop'
        self.run_iopc(
            f, False, 'attribute ctype expects at least one argument'
        )

    def test_attrs_bad_ctypes(self) -> None:
        f = 'attrs_bad_ctypes.iop'
        self.run_iopc(f, False, 'invalid ctype `invalid`: missing __t suffix')

    def test_attrs_bad_nb_args(self) -> None:
        f = 'attrs_bad_nb_args.iop'
        self.run_iopc(f, False, 'attribute prefix expects 1 arguments, got 0')

    # }}}
    # {{{ Generic attributes

    def test_generic_invalid_value(self) -> None:
        self.run_iopc(
            'generic_attrs_invalid_1.iop',
            False,
            "unable to parse value for generic argument 'test:gen1'",
        )

    def test_generic_invalid_key(self) -> None:
        self.run_iopc(
            'generic_attrs_invalid_2.iop',
            False,
            'generic attribute name (namespaces:id) expected, '
            'but got identifier instead',
        )

    def test_generic_repeated_key(self) -> None:
        self.run_iopc(
            'generic_attrs_invalid_3.iop',
            False,
            "generic attribute 'test:gen3' must be unique for "
            'each IOP object',
        )

    def test_generic_invalid_len(self) -> None:
        self.run_iopc(
            'generic_attrs_invalid_4.iop',
            False,
            'error: `)` expected, but got `,` instead',
        )

    def test_generic_json(self) -> None:
        f = 'json_generic_attributes'
        g = os.path.join(TEST_PATH, f)
        self.run_iopc_pass(f + '.iop', 'C,json')
        self.run_gcc(f + '.iop')
        for lang in ['json', 'c']:
            self.check_ref(g, lang)
        self.run_iopc(
            'json_generic_invalid1.iop',
            False,
            'error: `:` expected, but got `)` instead',
        )
        self.run_iopc(
            'json_generic_invalid2.iop',
            False,
            'error: invalid token when parsing json value',
        )
        self.run_iopc(
            'json_generic_invalid3.iop',
            False,
            'error: string expected, but got `,` instead',
        )
        self.run_iopc(
            'json_generic_invalid4.iop',
            False,
            'error: `]` expected, but got integer instead',
        )
        self.run_iopc(
            'json_generic_invalid5.iop',
            False,
            'error: `)` expected, but got identifier instead',
        )

    @z.ZFlags('redmine_56755')
    def test_generic_json_unterminated(self) -> None:
        self.run_iopc(
            'json_generic_invalid6.iop', False, '7:0:unterminated string'
        )

    def test_generic_invalid_name(self) -> None:
        self.run_iopc(
            'generic_attrs_invalid_name.iop',
            False,
            'invalid name for generic attribute: `=` is forbidden',
        )

    # }}}
    # {{{ References

    def test_reference_valid(self) -> None:
        f = 'reference.iop'
        self.run_iopc(f, True, None)
        self.run_gcc(f)

    def test_reference_invalid(self) -> None:
        self.run_iopc(
            'reference_invalid_1.iop',
            False,
            'references can only be applied to structures or unions',
        )
        self.run_iopc(
            'reference_invalid_2.iop',
            False,
            'references can only be applied to structures or unions',
        )
        self.run_iopc(
            'reference_invalid_3.iop',
            False,
            'references can only be applied to structures or unions',
        )
        self.run_iopc(
            'reference_invalid_4.iop',
            False,
            'references can only be applied to structures or unions',
        )
        self.run_iopc('reference_invalid_5.iop', False, 'circular dependency')
        self.run_iopc(
            'reference_invalid_6.iop',
            False,
            'identifier expected, but got `?` instead',
        )
        self.run_iopc(
            'reference_invalid_7.iop',
            False,
            'identifier expected, but got `&` instead',
        )
        self.run_iopc(
            'reference_invalid_8.iop',
            False,
            'referenced static members are forbidden',
        )
        self.run_iopc('reference_invalid_9.iop', False, 'circular dependency')

    # }}}
    # {{{ Code generation

    def test_json(self) -> None:
        self.check_code_gen_all_langs('tstjson')

    def test_dox(self) -> None:
        self.check_code_gen_all_langs('tstdox')

    def test_gen(self) -> None:
        self.check_code_gen_all_langs('tstgen')

    def test_typedef(self) -> None:
        self.check_code_gen_all_langs('typedef_valid')

    @z.ZFlags('redmine_50352')
    def test_unions_use_enums(self) -> None:
        f1 = ('typedef1.iop', 'unions_use_enums')
        f2 = ('attrs_valid.iop', 'unions_use_enums_ctype')

        # failing case
        self.run_iopc_pass(f1[0])
        self.run_gcc(f1[1], expect_pass=False)
        # all field definitions for a ctyped union still work
        self.run_iopc(f2[0], True, None)
        self.run_gcc(f2[1], expect_pass=True)

    # }}}
    # {{{ Various

    def test_default_char_valid(self) -> None:
        self.run_iopc_pass('pkg_d.iop')

    def test_same_as(self) -> None:
        self.run_iopc_pass('same_as.iop')
        self.run_gcc('same_as.iop')
        self.check_file(
            'same_as.iop.c',
            wanted=True,
            string_list=[
                'same_as__struct1__desc_fields',
                'same as same_as.Struct1',
                'same_as__union1__desc_fields',
                'same as same_as.Union1',
                'same_as__class1__desc_fields',
                'same as same_as.Class1',
                'same_as__interface1__bar_args__desc_fields',
                'same_as__interface1__bar_res__desc_fields',
                'same_as__interface1__bar_exn__desc_fields',
                'same as same_as.Interface1.barArgs',
                'same as same_as.Interface1.barRes',
                'same as same_as.Interface1.barExn',
            ],
        )
        self.check_file(
            'same_as.iop.c',
            wanted=False,
            string_list=[
                'same_as__struct2__desc_fields',
                'same as same_as.Struct3',
                'same as same_as.Struct4',
                'same_as__union2__desc_fields',
                'same_as__class2__desc_fields',
                'same_as__interface1__foo_args__desc_fields',
                'same_as__interface1__foo_res__desc_fields',
                'same_as__interface1__foo_exn__desc_fields',
                'same_as__interface2__rpc_args__desc_fields',
                'same_as__interface2__rpc_res__desc_fields',
                'same_as__interface2__rpc_exn__desc_fields',
            ],
        )

    def test_struct_noreorder(self) -> None:
        f = 'struct_noreorder.iop'
        self.run_iopc(f, True, None)
        self.run_gcc(f)

    def test_unknown_pkg(self) -> None:
        self.run_iopc_fail(
            'unknown_pkg.iop',
            'unable to find file `unknown.iop` in the include path',
        )

    def test_invalid_pkg_syntax(self) -> None:
        self.run_iopc_fail(
            'invalid_pkg_syntax.iop',
            'package expected, but got packag instead',
        )

    def test_unknown_file(self) -> None:
        self.run_iopc_fail('unknown_file.iop', 'unable to open file')

    def test_no_out_nor_throw(self) -> None:
        self.run_iopc_fail(
            'async_candidate.iop',
            ('no `out` nor `throw` for function `asyncCandidate`'),
        )

    def test_dup_struct(self) -> None:
        self.run_iopc(
            'duplicated_struct.iop',
            False,
            'error: something named `TopupEvent` already exists',
        )

    def test_empty(self) -> None:
        self.run_iopc_fail('empty.iop', 'error: unexpected end of file')

    def test_dox_invalid(self) -> None:
        self.run_iopc_fail(
            'tstdox_invalid1.iop',
            ('doxygen unrelated `in` argument `unknown` for RPC `funA`'),
        )
        self.run_iopc_fail(
            'tstdox_invalid2.iop',
            ('error: invalid identifier when parsing json value'),
        )

    def test_check_name(self) -> None:
        err_str = 'error: You_Shall_Not_Pass contains a _'

        self.run_iopc_fail('check_name_class.iop', err_str)
        self.run_iopc_fail('check_name_struct.iop', err_str)
        self.run_iopc_fail('check_name_enum.iop', err_str)
        self.run_iopc_fail('check_name_union.iop', err_str)
        self.run_iopc_fail('check_name_interface.iop', err_str)

        self.run_iopc_fail(
            'check_name_field.iop',
            "error: identifier 'You_Shall_Not_Pass' contains a _",
        )
        self.run_iopc_fail(
            'check_name_rpc.iop', 'error: you_Shall_Not_Pass contains a _'
        )

    def test_missing_iface(self) -> None:
        self.run_iopc_fail(
            'missing_iface.iop',
            'error: unable to find any pkg providing interface `MyIfaceA`',
        )

    def test_missing_module(self) -> None:
        self.run_iopc_fail(
            'missing_module.iop',
            'error: unable to find any pkg providing module `MyModuleA`',
        )

    @z.ZFlags('redmine_69370')
    def test_error_in_other_pkg(self) -> None:
        self.run_iopc_fail(
            'nr_enum_error.iop',
            [
                'error: identifier expected, but got integer instead',
            ],
        )

    def test_stdin(self) -> None:
        # Run in a temporary directory, where iopc writes its output
        with tempfile.TemporaryDirectory() as tmpdir:
            res = subprocess.run(
                [os.path.abspath(IOPC), '-lc'],
                cwd=tmpdir,
                input=b'package tst;\nstruct A { int a; };\n',
                stderr=subprocess.PIPE,
                check=False,
            )
            self.assertEqual(res.returncode, 0, res.stderr)
            self.assertTrue(os.path.exists(os.path.join(tmpdir, 'tst.iop.h')))

    # }}}
    # {{{ Lexer errors

    def test_lexer_errors(self) -> None:
        cases = (
            ('struct A { double a = 1.0e999; };', 'double overflow'),
            ('struct A { int a = 07z; };', 'invalid integer extension'),
            ('/** unterminated', 'unterminated doxygen comment'),
            ('/** \\param[in', 'unterminated doxygen param at EOF'),
            ('struct A { int a; };\n$', 'unexpected char `$`'),
        )
        for src, error in cases:
            self.run_iopc_src('package tst;\n' + src, error)

    def test_lexer_dox_param_syntax(self) -> None:
        # A malformed direction list is a warning: the direction is then
        # missing
        cases = (
            '/** \\param[in;] a foo */',
            '/** \\param[in,,out] a foo */',
            '/// \\param[in;] a foo\n',
        )
        for comment in cases:
            self.run_iopc_src(
                'package tst;\n'
                'interface I {\n'
                f'    {comment}\n'
                '    f in (int a) out void;\n'
                '};\n',
                [
                    'warning: doxygen param syntax error',
                    'error: doxygen param direction not specified',
                ],
            )

    # }}}
    # {{{ Parser errors

    def test_parser_unexpected_tokens(self) -> None:
        cases = (
            ('', 'unexpected end of file'),
            ('<<', 'got `<<` instead'),
            ('>>', 'got `>>` instead'),
            ('**', 'got `**` instead'),
            ('1.5', 'got double instead'),
            ('true', 'got boolean instead'),
            ('/** a */', 'got doxygen comment instead'),
            ('@foo', 'got attribute instead'),
        )
        for tok, error in cases:
            self.run_iopc_src(f'package tst {tok}', error)

        self.run_iopc_src('package tst;\n@(', 'unexpected end of file')
        self.run_iopc_src('package tst;\nenum E {', 'unexpected end of file')

    def test_parser_package_errors(self) -> None:
        cases = (
            (
                'package Tst;',
                "first character must be lowercase (got `Tst')",
            ),
            ('package tst.;', 'identifier expected, but got `;` instead'),
            ('package tst.Foo;', '`;` expected, but got `.` instead'),
            ('package other;', 'incorrect package name'),
        )
        for src, error in cases:
            self.run_iopc_src(src, error)

        # The file at the path of the package is not the compiled file
        self.run_iopc_src(
            'package a.tst;\n',
            'incorrect package name',
            deps={'a/tst.iop': 'package a.tst;\n'},
        )

    def test_parser_toplevel_errors(self) -> None:
        iface = 'interface I { f in void out void; };\n'

        cases = (
            ('@foo\nstruct A { int a; };', 'incorrect attribute name'),
            ('struct A { int a; };\n42', 'expected identifier'),
            ('foo A { };', 'unexpected keyword `foo`'),
            (
                'abstract abstract class A : 1 { int a; };',
                'repetition of `abstract` keyword',
            ),
            (
                'local local class A : 1 { int a; };',
                'repetition of `local` keyword',
            ),
            ('local struct A { int a; };', 'only classes can be local'),
            (
                'struct A { int a; };\nenum A { B, };',
                'something named `A` already exists',
            ),
            (
                'struct A { int a; };\ntypedef int A;',
                'something named `A` already exists',
            ),
            (
                iface + 'interface I { g in void out void; };',
                'interface named `I` already exists',
            ),
            (iface + 'module I { };', 'something named `I` already exists'),
            (
                iface + 'snmpIface I : 2 : Intersec { };',
                'snmpIface named `I` already exists',
            ),
            ('typedef int foo;', 'first character must be uppercase'),
            ('typedef int My_Int;', "identifier 'My_Int' contains a _"),
        )
        for src, error in cases:
            self.run_iopc_src('package tst;\n' + src, error)

    def test_parser_field_errors(self) -> None:
        cases = (
            ('1 int a;', '`:` expected, but got identifier instead'),
            ('0: int a;', 'tag is too small (must be >= 1, got 0)'),
            ('1: int a; 1: int b;', 'tag 1 is used twice'),
            ('int a; int a;', 'field name `a` is already in use'),
            ('int Abc;', 'first character must be lowercased (got Abc)'),
            ('int auto;', 'auto is a reserved keyword'),
            ('int class;', 'class is a keyword in some languages'),
            ('int a int b;', '`;` expected, but got identifier instead'),
            ('as a;', 'unable to find file `as.iop` in the include path'),
            (
                'int? a = 1;',
                'default values for non required fields makes no sense',
            ),
        )
        for fields, error in cases:
            self.run_iopc_src(
                f'package tst;\nstruct A {{ {fields} }};', error
            )

        self.run_iopc_src(
            'package tst;\nunion U { int a = 1; };',
            'default values are forbidden in union types',
        )

    def test_parser_enum_errors(self) -> None:
        self.run_iopc_src(
            'package tst;\nenum E { Ab, };',
            'this token should be all uppercase',
        )
        # The default name E_X and the prefixed name P_X of X are both
        # duplicated
        self.run_iopc_src(
            'package tst;\n@prefix(P)\nenum E { X, X, };',
            'enum field name `X` is used twice',
        )
        # A prefix equal to the default one is ignored
        self.run_iopc_src(
            'package tst;\n@prefix(MY_ENUM)\nenum MyEnum { A, B, };\n'
            'struct S { MyEnum e = MY_ENUM_B; };'
        )

    def test_parser_constant_errors(self) -> None:
        cases = (
            ('1 2', "error when feeding the constant folder with `2'"),
            ('1 -2', "error when feeding the constant folder with `-2'"),
            ('* 2', "error when feeding the constant folder with `*'"),
            ('1 )', "error when feeding the constant folder with `)'"),
            ('<< 2', "error when feeding the constant folder with `<<'"),
            ('>> 2', "error when feeding the constant folder with `>>'"),
            ('** 2', "error when feeding the constant folder with `**'"),
            ('(1', 'invalid arithmetic expression'),
            ('1 + FOO', "unknown enumeration value `FOO'"),
            # E_X is the default name of X, without the @prefix(P) attribute
            ('1 E_X', "error when feeding the constant folder with `0'"),
            ('1 P_X', "error when feeding the constant folder with `0'"),
        )
        for defval, error in cases:
            self.run_iopc_src(
                'package tst;\n'
                '@prefix(P)\n'
                'enum E { X, };\n'
                f'struct A {{ int a = {defval}; }};',
                error,
            )

        iop_json = self.run_iopc_json(
            'package tst;\nstruct A { int a = 8 >> 2; };'
        )
        self.assertEqual(iop_json['objects'][0]['fields']['a']['default'], 2)

    def test_parser_struct_errors(self) -> None:
        cases = (
            (
                'snmpObj A : 1 { int a; };',
                'snmpObj `A` needs a snmpObj parent',
            ),
            ('snmpObj A { int a; };', 'snmpObj `A` needs a snmpObj parent'),
            (
                'snmpIface I : 2 : Intersec, Intersec { };',
                'multiple inheritance is not supported',
            ),
            ('snmpIface I { };', 'snmpIface `I` needs a snmpObj parent'),
        )
        for src, error in cases:
            self.run_iopc_src('package tst;\n' + src, error)

    def test_parser_rpc_errors(self) -> None:
        cases = (
            (
                'f in void out null throw void;',
                'async functions cannot throw',
            ),
            (
                'f in int out void;',
                'a structure (or a union) type was expected here (got int)',
            ),
            (
                '@ctype(foo__t) f in void out void;',
                'attribute ctype does not apply to rpc',
            ),
            ('1 f in void out void;', '`:` expected'),
            ('0: f in void out void;', 'tag is too small'),
            ('f in void out void }', '`;` expected, but got `}` instead'),
            (
                '1: f in void out void; 1: g in void out void;',
                'tag 1 is used twice',
            ),
            (
                'f in void out void; f in void out void;',
                'a function `f` already exists',
            ),
        )
        for rpcs, error in cases:
            self.run_iopc_src(
                f'package tst;\ninterface I {{ {rpcs} }};', error
            )

        cases = (
            ('interface i { };', 'first character must be uppercase'),
            ('interface I ;', '`{` expected, but got `;` instead'),
            (
                'interface I { f in void out void; }',
                'unexpected end of file',
            ),
        )
        for src, error in cases:
            self.run_iopc_src('package tst;\n' + src, error)

    def test_parser_snmp_rpc_errors(self) -> None:
        obj = 'snmpObj O : 1 : Intersec { /** D. */ int a; };\n'

        cases = (
            ('f in void;', 'void is not supported by snmpIface RPCs'),
            ('f in null;', 'null is not supported by snmpIface RPCs'),
            ('f in O;', 'snmpIface RPC argument must be anonymous'),
        )
        for rpc, error in cases:
            self.run_iopc_src(
                'package tst;\n'
                f'{obj}snmpIface I : 2 : O {{ /** D. */ {rpc} }};',
                error,
            )

        cases = (
            ('tst..O', 'invalid snmpParamsFrom `tst..O`'),
            ('unknown.O', 'unable to find file `unknown.iop`'),
        )
        for params_from, error in cases:
            self.run_iopc_src(
                f'package tst;\n{obj}@snmpParamsFrom({params_from})\n'
                'snmpIface I : 2 : O { /** D. */ f in (a); };',
                error,
            )

    def test_parser_module_errors(self) -> None:
        iface = 'interface I { f in void out void; };\n'

        cases = (
            ('module M { 0: I a; };', 'tag is too small'),
            (
                'module M { I my_iface; };',
                "identifier 'my_iface' contains a _",
            ),
            ('module M { I a; I a; };', 'field name `a` is already in use'),
            ('module M { 1: I a; 1: I b; };', 'tag 1 is used twice'),
            ('module m { };', 'first character must be uppercase'),
            ('module M : 1 { };', 'identifier expected, but got integer'),
            ('module M ;', '`{` expected, but got `;` instead'),
            ('module M { I a };', '`;` expected, but got `}` instead'),
            ('module M { I a; }', 'unexpected end of file'),
        )
        for src, error in cases:
            self.run_iopc_src('package tst;\n' + iface + src, error)

        # A module can inherit without a body
        self.run_iopc_src(
            'package tst;\n' + iface + 'module N { I a; };\nmodule M : N;'
        )

    def test_parser_attr_errors(self) -> None:
        cases = (
            ('@min(foo=1)', 'int', 'incorrect argument name'),
            ('@length(value=1, value=2)', 'string', 'duplicated argument'),
            ('@length(1, 2)', 'string', 'too many arguments'),
            (
                '@minOccurs(0)',
                'int[]',
                'zero value invalid for attribute minOccurs',
            ),
            ('@min', 'int', 'attribute arguments missing'),
            ('@nonEmpty()', 'string', 'attribute should not have arguments'),
            (
                '@length(1) @length(2)',
                'string',
                'attribute length must be unique',
            ),
            (
                '@minOccurs(1)',
                'int?',
                'attribute minOccurs does not apply to optional fields',
            ),
            ('@minLength(1)', 'bool', 'does not apply to boolean'),
            ('@minLength(1)', 'double', 'does not apply to double'),
            ('@min(1)', 'string', 'does not apply to string'),
            ('@min(1)', 'bytes', 'does not apply to data'),
            ('@min(1)', 'xml', 'does not apply to xml'),
        )
        for attr, field, error in cases:
            self.run_iopc_src(
                f'package tst;\nstruct A {{ {attr} {field} a; }};', error
            )

        obj = 'snmpObj O : 1 : Intersec { /** D. */ int a; };\n'
        cases = (
            (
                '@min(1)\nstruct A { int a; };',
                'does not apply to declarations',
            ),
            (
                '@prefix(A)\nclass C : 1 { int a; };',
                'does not apply to class',
            ),
            (
                (
                    'interface I { f in void out void; };\n'
                    '@ctype(a__t)\nmodule M { I a; };'
                ),
                'does not apply to module',
            ),
            (
                '@ctype(a__t)\n' + obj,
                'attribute ctype does not apply to snmpObj',
            ),
            (
                obj + '/** D. */\n@ctype(a__t)\n'
                'snmpTbl T : 2 : O { /** D. */ @snmpIndex int a; };',
                'attribute ctype does not apply to snmpTbl',
            ),
            (
                obj + '@snmpParamsFrom(O)\n@(ns:key)\n'
                'snmpIface I : 2 : O { /** D. */ f in (a); };',
                'attribute generic does not apply to snmpIface',
            ),
        )
        for src, error in cases:
            self.run_iopc_src('package tst;\n' + src, error)

    def test_parser_generic_attr_json(self) -> None:
        iop_json = self.run_iopc_json(
            'package tst;\n'
            '@(ns:key, a: -1, b: true, c: null, d: { e: false })\n'
            'struct A { int a; };'
        )
        gen_attrs = iop_json['objects'][0]['genAttrs']

        self.assertEqual(
            gen_attrs['ns:key'],
            {
                'type': 'object',
                'value': {'a': -1, 'b': True, 'c': None, 'd': {'e': False}},
            },
        )

    def test_parser_dox_errors(self) -> None:
        cases = (
            ('\\param a foo', 'doxygen param direction not specified'),
            (
                '\\param[in,out] a foo',
                'more than one doxygen param direction',
            ),
            ('\\param[foo] a foo', 'unsupported doxygen param direction'),
            ('\\param[in] a,a foo', 'doxygen duplicated `in` argument `a`'),
        )
        for comment, error in cases:
            self.run_iopc_src(
                'package tst;\n'
                'interface I {\n'
                f'    /** {comment} */\n'
                '    f in (int a) out void;\n'
                '};\n',
                error,
            )

        self.run_iopc_src(
            'package tst;\n/** \\param[in] a foo */\nstruct A { int a; };',
            'unrelated doxygen keyword: `param`',
        )

    def test_parser_dox(self) -> None:
        iop_json = self.run_iopc_json(
            'package tst;\n'
            '/**\n'
            ' *\n'
            ' * Details.\n'
            ' */\n'
            'struct A { int a; };\n'
            '/** First comment. */\n'
            '/** Second\n'
            ' *\n'
            ' * Third. */\n'
            'struct B { int a; };\n'
            'interface I {\n'
            '    /** \\param[in] a */\n'
            '    f in (int a) out void;\n'
            '};\n'
        )
        objects = iop_json['objects']

        # The empty first paragraph is not a brief
        self.assertEqual(objects[0]['help'], {'details': 'Details.'})
        # Consecutive comments are merged
        self.assertEqual(
            objects[1]['help'],
            {'brief': 'First comment', 'details': 'Second\nThird.'},
        )
        # A \param with no text gives no help to the argument
        self.assertNotIn('help', objects[2]['fields']['a'])

    # }}}
    # {{{ Typer errors

    def test_typer_defval_errors(self) -> None:
        cases = (
            ('byte a = 200;', 'invalid default value on byte field: 200'),
            (
                '@max(10) uint a = 20;',
                'violation of @max constraint: 20 > 10',
            ),
            ('@min(10) uint a = 5;', 'violation of @min constraint: 5 < 10'),
            (
                '@max(1.5) double a = 2.5;',
                'violation of @max constraint: 2.500000 > 1.500000',
            ),
            (
                '@min(1.5) double a = 0.5;',
                'violation of @min constraint: 0.500000 < 1.500000',
            ),
            (
                '@minLength(5) string a = "ab";',
                'violation of @minLength constraint: 2 < 5',
            ),
            (
                '@nonEmpty string a = "";',
                'violation of @nonEmpty constraint',
            ),
            (
                'B b = 1;',
                "default values aren't allowed for unions or structures",
            ),
        )
        for field, error in cases:
            self.run_iopc_src(
                'package tst;\n'
                'struct B { int a; };\n'
                f'struct A {{ {field} }};',
                error,
            )

    def test_typer_other_pkg_errors(self) -> None:
        other = {
            'other.iop': (
                'package other;\n'
                'interface J { f in void out void; };\n'
                'module N { J j; };\n'
            )
        }

        cases = (
            (
                'module M { other.I i; };',
                'unable to find interface `I` in pkg `other`',
            ),
            (
                'module M : other.Unknown { };',
                'unable to find module `Unknown` in pkg `other`',
            ),
            (
                'struct A { other.Unknown u; };',
                'unable to find type `Unknown` in pkg `other`',
            ),
            (
                'module M : other.N { other.J k; };',
                'module M cannot extend other.N, both define a tag 1',
            ),
        )
        for src, error in cases:
            self.run_iopc_src('package tst;\n' + src, error, deps=other)

        self.run_iopc_src(
            'package tst;\n'
            'interface I { f in void out void; };\n'
            'module N { I a; };\n'
            'module M : N { 2: I a; };\n',
            'module M cannot extend tst.N, both define an interface a',
        )

    def test_typer_circular_modules(self) -> None:
        iface = 'interface I { f in void out void; };\n'

        # Each module inherits from a module of the other package
        self.run_iopc_src(
            'package tst;\n' + iface + 'module P { I i; };\n'
            'module M : other.N { };\n',
            [
                'circular dependency',
                'from: in package tst, module M, needs package other',
                'from: in package other, module N, needs package tst',
            ],
            deps={'other.iop': 'package other;\nmodule N : tst.P { };\n'},
        )

        # Each module uses an interface of the other package
        self.run_iopc_src(
            'package tst;\n' + iface + 'module M { other.J j; };\n',
            'circular dependency',
            deps={
                'other.iop': (
                    'package other;\n'
                    'interface J { f in void out void; };\n'
                    'module N { tst.I i; };\n'
                )
            },
        )

    def test_typer_snmp_errors(self) -> None:
        obj = 'snmpObj O : 1 : Intersec { /** D. */ int a; };\n'

        self.run_iopc_src(
            'package tst;\nstruct S { int a; };\n'
            '/** D. */\nsnmpTbl T : 1 : S { /** D. */ @snmpIndex int a; };',
            'parent object `S` is not a snmpObj',
        )
        self.run_iopc_src(
            f'package tst;\n{obj}'
            'snmpIface I : 2 : O { /** D. */ f in (a); };',
            'snmpIface should have an attribute snmpParamsFrom',
        )
        # The other attributes of the snmpIface are ignored
        self.run_iopc_src(
            f'package tst;\n{obj}@deprecated\n@snmpParamsFrom(O)\n'
            'snmpIface I : 2 : O { /** D. */ f in (b); };',
            'field `b` is not found in any of the snmpObjs',
        )

    # }}}
    # {{{ Backends

    def test_backend_json_fields(self) -> None:
        iop_json = self.run_iopc_json(
            'package tst;\n'
            'struct A {\n'
            '    string s = "\\b\\f\\r\\t\\x01";\n'
            '    bool b = true;\n'
            '    @deprecated int d;\n'
            '    @(ns:k) int g;\n'
            '    @forceFieldName int f_f;\n'
            '    @minLength(1) string ml = "ab";\n'
            '    @nonEmpty string ne = "x";\n'
            '};\n'
        )
        fields = iop_json['objects'][0]['fields']

        self.assertEqual(fields['s']['default'], '\b\f\r\t\x01')
        self.assertIs(fields['b']['default'], True)
        self.assertIs(fields['d']['deprecated'], True)
        self.assertIn('ns:k', fields['g']['genAttrs'])
        self.assertIn('f_f', fields)
        self.assertEqual(fields['ml']['constraints'], {'minLength': 1})
        self.assertEqual(fields['ne']['constraints'], {'nonEmpty': True})

    def test_backend_typescript_snmp(self) -> None:
        # The TypeScript backend ignores the SNMP objects and interfaces
        with tempfile.TemporaryDirectory() as tmpdir:
            self.run_iopc_src(
                'package tst;\n'
                'snmpObj O : 1 : Intersec { /** D. */ int a; };\n'
                '@snmpParamsFrom(O)\n'
                'snmpIface I : 2 : O { /** D. */ f in (a); };\n',
                args=('-ltypescript',),
                cwd=tmpdir,
            )
            with open(os.path.join(tmpdir, 'tst.iop.ts'), 'r') as f:
                ts = f.read()

        self.assertNotIn(' O ', ts)
        self.assertIn('export namespace interfaces {\n}', ts)

    # }}}
    # {{{ Command line

    def test_cmdline_usage(self) -> None:
        res = self.run_iopc_cmd('-V')
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertTrue(res.stdout.strip())

        res = self.run_iopc_cmd('-h')
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertIn('Usage: iopc [options] <iop file>', res.stdout)

        res = self.run_iopc_cmd('--foo')
        self.assertEqual(res.returncode, 1, res.stderr)
        self.assertIn("unknown option `foo'", res.stderr)

    def test_cmdline_errors(self) -> None:
        src = 'package tst;\nstruct A { int a; };\n'

        cases = (
            ((), 'no language specified'),
            (('-lfoo',), 'unsupported language `foo`'),
            (
                ('-lc', '--c-output-path', 'tst.iop/out'),
                'cannot create output directory `tst.iop/out`',
            ),
            (
                ('-lc', '-o', 'out', '--c-resolve-includes'),
                'outdir and --c-resolve-includes are incompatible',
            ),
        )
        for args, error in cases:
            self.run_iopc_src(src, error, args=args)

        # An empty class id range does not restrict the class ids
        src = 'package tst;\nclass A : 5 { int a; };\n'
        self.run_iopc_src(
            src,
            'id is too large (must be <= 2, got 5)',
            args=('-lc', '--class-id-range', '1-2'),
        )
        self.run_iopc_src(src, args=('-lc', '--class-id-range', ''))

    def test_cmdline_stdin(self) -> None:
        with tempfile.TemporaryDirectory() as tmpdir:
            res = self.run_iopc_cmd(
                '-lc',
                cwd=tmpdir,
                stdin='package tst;\nstruct A { 1 int a; };\n',
            )
            self.assertEqual(res.returncode, 255)
            self.assertIn('<stdin>:2:', res.stderr)

    def test_cmdline_include_path(self) -> None:
        src = 'package tst;\nstruct A { dep.B b; };\n'
        deps = {'inc/dep.iop': 'package dep;\nstruct B { int b; };\n'}

        self.run_iopc_src(
            src,
            'unable to find file `dep.iop` in the include path',
            deps=deps,
        )
        # The include path is a list of directories separated by `:`, where
        # an empty item is the working directory
        for incpath in ('inc', 'unknown::inc', ':inc:'):
            self.run_iopc_src(src, args=('-lc', '-I', incpath), deps=deps)

        # The standard input has no directory: iopc looks for its imports
        # in the include path only, where an empty item is the working
        # directory
        with tempfile.TemporaryDirectory() as tmpdir:
            self.write_files(tmpdir, {'dep.iop': deps['inc/dep.iop']})
            res = self.run_iopc_cmd(
                '-lc', '-I', 'unknown', cwd=tmpdir, stdin=src
            )
            self.assertEqual(res.returncode, 255)
            self.assertIn('unable to find file `dep.iop`', res.stderr)

            for incpath in (':unknown', 'unknown:'):
                res = self.run_iopc_cmd(
                    '-lc', '-I', incpath, cwd=tmpdir, stdin=src
                )
                self.assertEqual(res.returncode, 0, res.stderr)

    def test_cmdline_depends(self) -> None:
        src = (
            'package tst;\n'
            'struct A { dep.B b; weak.C? c; };\n'
            'interface I { f in rpc.D out void; };\n'
        )
        deps = {
            'inc/dep.iop': 'package dep;\nstruct B { int b; };\n',
            'inc/weak.iop': 'package weak;\nstruct C { int c; };\n',
            'inc/rpc.iop': 'package rpc;\nstruct D { int d; };\n',
        }

        with tempfile.TemporaryDirectory() as tmpdir:
            self.run_iopc_src(
                src,
                args=('-I', 'inc', '-d', 'out/tst.dep'),
                deps=deps,
                cwd=tmpdir,
            )
            with open(os.path.join(tmpdir, 'out/tst.dep'), 'r') as f:
                self.assertEqual(
                    f.read(), 'inc/dep.iop\ninc/weak.iop\ninc/rpc.iop\n'
                )

        cases = (
            ('tst.iop/tst.dep', 'cannot create directory `tst.iop`'),
            ('inc', 'cannot write file `inc`'),
        )
        for depends, error in cases:
            self.run_iopc_src(
                src, error, args=('-I', 'inc', '-d', depends), deps=deps
            )

    def test_cmdline_output_errors(self) -> None:
        with tempfile.TemporaryDirectory() as tmpdir:
            self.write_files(
                tmpdir,
                {
                    'a/tst.iop': 'package a.tst;\nstruct A { int a; };\n',
                    'out/a': '',
                },
            )
            os.mkdir(os.path.join(tmpdir, 'out/tst.iop.c'))

            # The JSON backend writes the file in the directory of the package
            res = self.run_iopc_cmd(
                '-ljson', '-o', 'out', 'a/tst.iop', cwd=tmpdir
            )
            self.assertEqual(res.returncode, 255)
            self.assertIn('cannot create directory `out/a`', res.stderr)

            # A directory has the name of the C file
            res = self.run_iopc_cmd(
                '-lc', '-o', 'out', 'a/tst.iop', cwd=tmpdir
            )
            self.assertEqual(res.returncode, 255)
            self.assertIn(
                'unable to remove existing file `out/tst.iop.c`', res.stderr
            )

    # }}}


if __name__ == '__main__':
    z.main()
