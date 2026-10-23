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

    def yamlfmt(self, *args: str, dso: bool = True) -> str:
        if dso:
            args = ('-d', TSTIOP_PLUGIN, '-t', 'tstiop.MyStructAOpt', *args)
        res = subprocess.run(
            [YAMLFMT, *args],
            cwd=self.dir,
            capture_output=True,
            text=True,
            check=False,
        )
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


if __name__ == '__main__':
    z.main()
