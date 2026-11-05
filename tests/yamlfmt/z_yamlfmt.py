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
"""Run yamlfmt on documents of the IOP types of tstiop."""

import os
import subprocess
import tempfile

from typing_extensions import override

import zpycore as z

SELF_PATH = os.path.dirname(os.path.realpath(__file__))
YAMLFMT = os.path.join(SELF_PATH, '../../src/tools/yamlfmt')
TSTIOP_PLUGIN = os.path.join(SELF_PATH, '../iop/zchk-tstiop-plugin.so')


@z.ZGroup
class YamlfmtTest(z.TestCase):
    @override
    def setUp(self) -> None:
        tmpdir = tempfile.TemporaryDirectory()
        self.addCleanup(tmpdir.cleanup)
        self.dir = tmpdir.name

    def write(self, name: str, content: str) -> None:
        with open(os.path.join(self.dir, name), 'w') as f:
            f.write(content)

    def check_file(self, name: str, content: str) -> None:
        with open(os.path.join(self.dir, name)) as f:
            self.assertEqual(f.read(), content)

    def run_yamlfmt(
        self, *args: str, dso: bool = True
    ) -> subprocess.CompletedProcess[str]:
        if dso:
            args = ('-d', TSTIOP_PLUGIN, '-t', 'tstiop.MyStructAOpt', *args)
        return subprocess.run(
            [YAMLFMT, *args],
            cwd=self.dir,
            capture_output=True,
            text=True,
            check=False,
        )

    def yamlfmt(self, *args: str, dso: bool = True) -> str:
        res = self.run_yamlfmt(*args, dso=dso)
        self.assertEqual(res.returncode, 0, res.stderr)
        return res.stdout

    # {{{ Numbers and booleans in a string field

    def test_string_field(self) -> None:
        # j is a string field and m a double field: the unpacker takes the
        # text of a number or a boolean in j
        self.write('top.yml', 'j: 1.50\nm: 1.50\n')
        self.assertEqual(self.yamlfmt('top.yml'), 'j: 1.50\nm: 1.5\n')

        # A string that starts with '-' or '.' is quoted
        for text, out in (
            ('007', '007'),
            ('true', 'true'),
            ('-1.5', '"-1.5"'),
            ('.5', '".5"'),
        ):
            self.write('value.yml', f'j: {text}\n')
            self.assertEqual(self.yamlfmt('value.yml'), f'j: {out}\n')

    def test_class_field(self) -> None:
        # the tag of the object gives the class of the field, and its
        # string fields
        doc = (
            'cls2: !tstiop.MyClass3\n'
            '  int1: 1\n'
            '  int2: 2\n'
            '  int3: 3\n'
            '  bool1: true\n'
            '  string1: 007\n'
        )
        self.write('class.yml', doc)
        self.assertEqual(self.yamlfmt('class.yml'), doc)

    def test_include_override(self) -> None:
        # an include with an override, inside an included file: the packer
        # writes the original value back in the file of the include
        self.write('b.yml', 'j: 1.50\nm: 2\n')
        self.write('a.yml', '!include:b.yml\nj: foo\n')
        self.write('main.yml', '!include:a.yml\n')
        os.mkdir(os.path.join(self.dir, 'out'))
        self.yamlfmt('main.yml', '-o', 'out/main.yml')
        self.check_file('out/main.yml', '!include:a.yml\n')
        self.check_file('out/a.yml', '!include:b.yml\nj: foo\n')
        self.check_file('out/b.yml', 'j: 1.50\nm: 2\n')

    def test_merge_key_override(self) -> None:
        # an include with an override, in a merge key
        self.write('b.yml', 'j: 1.50\nm: 2\n')
        doc = '<<: !include:b.yml\n  j: foo\nm: 3\n'
        self.write('main.yml', doc)
        os.mkdir(os.path.join(self.dir, 'out'))
        self.yamlfmt('main.yml', '-o', 'out/main.yml')
        self.check_file('out/main.yml', doc)
        self.check_file('out/b.yml', 'j: 1.50\nm: 2\n')

        # an inline source: the key after the merge key replaces a string
        # field, whose original value keeps its text
        doc = '<<: { j: 1.50 }\nj: foo\n'
        self.write('inline.yml', doc)
        self.assertEqual(self.yamlfmt('inline.yml'), doc)

        # the original value gives the class of a class field that the key
        # after the merge key replaces with another class
        doc = (
            '<<:\n'
            '  cls2: !tstiop.MyClass3\n'
            '    int1: 1\n'
            '    int2: 2\n'
            '    int3: 3\n'
            '    bool1: true\n'
            '    string1: 007\n'
            'cls2: !tstiop.MyClass2\n'
            '  int1: 1\n'
            '  int2: 2\n'
        )
        self.write('class.yml', doc)
        self.assertEqual(self.yamlfmt('class.yml'), doc)

    def test_variable(self) -> None:
        # a variable used in a string field and in a double field keeps one
        # name and its text
        self.write('b.yml', 'j: $(x)\nm: $(x)\n')
        doc = '!include:b.yml\nvariables:\n  x: 1.50\n'
        self.write('main.yml', doc)
        self.assertEqual(self.yamlfmt('main.yml'), doc)
        os.mkdir(os.path.join(self.dir, 'out'))
        self.yamlfmt('main.yml', '-o', 'out/main.yml')
        self.check_file('out/main.yml', doc)
        self.check_file('out/b.yml', 'j: $(x)\nm: $(x)\n')

        # the same when an override replaces one of the uses: its original
        # value keeps the text
        for replaced in ('j: foo\n', 'm: 3\n'):
            doc = '!include:b.yml\nvariables:\n  x: 1.50\n' + replaced
            self.write('main.yml', doc)
            self.yamlfmt('main.yml', '-o', 'out/main.yml')
            self.check_file('out/main.yml', doc)
            self.check_file('out/b.yml', 'j: $(x)\nm: $(x)\n')

    def test_negative_integer_override(self) -> None:
        # The unpacker refuses a negative integer in a string field: the
        # value that an override replaces stays a number
        self.write('neg.yml', 'j: -5\n')
        self.write('main.yml', '!include:neg.yml\nj: foo\n')
        os.mkdir(os.path.join(self.dir, 'out'))
        self.yamlfmt('main.yml', '-o', 'out/main.yml')
        self.check_file('out/neg.yml', 'j: -5\n')

    # }}}
    # {{{ Standard output

    def test_standard_tags(self) -> None:
        # Without -d, each tag of an object becomes a "_class" key. With -d,
        # the tags of the structs and the unions are dropped: the IOP
        # unpacker refuses a "_class" key on them.
        self.write(
            'tags.yml',
            '!tstiop.MyStructAOpt\n'
            'l: !tstiop.MyUnionA\n'
            '  ua: 1\n'
            'o: !tstiop.MyStructB\n'
            '  a: 2\n'
            'cls2: !tstiop.MyClass2\n'
            '  int1: 1\n'
            '  int2: 2\n',
        )
        self.assertEqual(
            self.yamlfmt('--standard', 'tags.yml', dso=False),
            '_class: tstiop.MyStructAOpt\n'
            'l:\n'
            '  _class: tstiop.MyUnionA\n'
            '  ua: 1\n'
            'o:\n'
            '  _class: tstiop.MyStructB\n'
            '  a: 2\n'
            'cls2:\n'
            '  _class: tstiop.MyClass2\n'
            '  int1: 1\n'
            '  int2: 2\n',
        )
        self.assertEqual(
            self.yamlfmt('--standard', 'tags.yml'),
            'l:\n'
            '  ua: 1\n'
            'o:\n'
            '  a: 2\n'
            'cls2:\n'
            '  _class: tstiop.MyClass2\n'
            '  int1: 1\n'
            '  int2: 2\n',
        )

        # so are the tags of the values that the presentation keeps, such
        # as a merge source that a key replaces
        self.write('b.yml', 'o: !tstiop.MyStructB\n  a: 2\n')
        self.write('main.yml', '<<: !include:b.yml\no:\n  a: 3\n')
        os.mkdir(os.path.join(self.dir, 'out'))
        self.yamlfmt('--standard', 'main.yml', '-o', 'out/main.yml')
        self.check_file('out/b.yml', 'o:\n  a: 2\n')

    # }}}

    # {{{ Compatibility check

    def test_check_compat_unbound_variable(self) -> None:
        # The product refuses a file that it loads if a variable is unbound:
        # with a type, the check refuses it too. Without a DSO, the check
        # only reads the YAML.
        self.write('unbound.yml', 'j: $(x)\n')
        res = self.run_yamlfmt('--check-compat', 'unbound.yml')
        self.assertEqual(res.returncode, 2, res.stderr)
        self.assertIn('there are unbound variables: x', res.stderr)
        self.yamlfmt('--check-compat', 'unbound.yml', dso=False)

    def test_check_compat_report(self) -> None:
        # each construct that changes meaning is printed, with the status 1
        self.write('quote.yml', "j: 'x'\n")
        res = self.run_yamlfmt('--check-compat', 'quote.yml', dso=False)
        self.assertEqual(res.returncode, 1, res.stderr)
        self.assertIn(
            'quote.yml:1:4: single quotes delimit the string', res.stdout
        )

        # only the IOP type tells that a string is in a bytes field
        self.write('bytes.yml', 'i: abcd\n')
        res = self.run_yamlfmt('--check-compat', 'bytes.yml', dso=False)
        self.assertEqual(res.returncode, 0, res.stderr)
        res = self.run_yamlfmt('--check-compat', 'bytes.yml')
        self.assertEqual(res.returncode, 1, res.stderr)
        self.assertIn(
            'bytes.yml:1:4: a string in a bytes field is decoded from Base64',
            res.stdout,
        )

        # the report of a file comes before the error of the next one, and
        # an error with no position names its file
        self.write('unbound.yml', 'j: $(x)\n')
        res = self.run_yamlfmt('--check-compat', 'quote.yml', 'unbound.yml')
        self.assertEqual(res.returncode, 2, res.stderr)
        self.assertIn('quote.yml:1:4: ', res.stdout)
        self.assertIn('unbound.yml: ', res.stderr)

        # a construct of an included file is reported in that file
        self.write('include.yml', '!include:quote.yml\n')
        res = self.run_yamlfmt('--check-compat', 'include.yml', dso=False)
        self.assertEqual(res.returncode, 1, res.stderr)
        self.assertIn('include.yml:1:1: in included file', res.stdout)
        self.assertIn(
            'quote.yml:1:4: single quotes delimit the string', res.stdout
        )

    def test_check_compat_error_file_name(self) -> None:
        # an error names its file once, even if the name of the file starts
        # the text of the error
        self.write('the', 'j: $(x)\n')
        res = self.run_yamlfmt('--check-compat', 'the')
        self.assertEqual(res.returncode, 2, res.stderr)
        self.assertEqual(
            res.stderr,
            'the: the document is invalid: there are unbound variables: x\n',
        )
        res = self.run_yamlfmt('--check-compat', 'missing.yml')
        self.assertEqual(res.returncode, 2, res.stderr)
        self.assertEqual(res.stderr.count('missing.yml'), 1, res.stderr)

    def test_check_compat_usage(self) -> None:
        # a usage error exits with 2, wherever the option is
        res = self.run_yamlfmt(
            '--bogus', '--check-compat', 'a.yml', dso=False
        )
        self.assertEqual(res.returncode, 2, res.stderr)
        res = self.run_yamlfmt(
            '--check-compat', '--bogus', 'a.yml', dso=False
        )
        self.assertEqual(res.returncode, 2, res.stderr)

        # outside this mode, yamlfmt takes one file
        res = self.run_yamlfmt('a.yml', 'b.yml', dso=False)
        self.assertEqual(res.returncode, 1, res.stderr)

    # }}}
    # {{{ Deletion of the input files

    def test_delete_included_twice(self) -> None:
        # A file included twice is deleted once
        self.write(
            'main.json',
            '{ "l": @include("u.json"), "lr": @include("u.json") }\n',
        )
        self.write('u.json', '{ "ua": 2 }\n')
        res = self.run_yamlfmt(
            '-j', 'main.json', '--delete', '-o', 'main.yml'
        )
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertEqual(
            res.stdout,
            'input file `main.json` deleted\ninput file `u.json` deleted\n',
        )
        self.assertEqual(res.stderr, '')

    # }}}


if __name__ == '__main__':
    z.main()
