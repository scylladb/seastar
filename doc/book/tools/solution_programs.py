#!/usr/bin/python3 -I
# The solutions book (solutions/*.md) shows most of its programs whole, and
# only once, so instead of keeping each one in a file of its own and
# including it, the book has the program itself, in a code block that names
# its file:
#
#     ```{.cpp source="examples/solutions/case-for-seastar-ex2.cc"}
#     #include <seastar/core/app-template.hh>
#     ...
#     ```
#
# This script writes each such program to its file, to build and run it:
#
#   solution_programs.py
#
# tools/check_examples.py runs it too. The files it writes are made from the
# book, so they're read-only, and git ignores them (examples/solutions/
# .gitignore, which this script writes, lists them): edit a program in the
# solution's Markdown file, and run this script again. A program the book
# shows in parts, or more than once, stays a file of its own, included with
# include="...".

import re
import sys
from pathlib import Path

book = Path(__file__).resolve().parent.parent
fence = re.compile(r'^(`{3,})\{([^}]*)\}\s*$')
source_attr = re.compile(r'\bsource="([^"]+)"')

def programs():
    """{path relative to the book: text} for every program in the solutions."""
    found = {}
    for md in sorted((book / 'solutions').glob('*.md')):
        lines = md.read_text().splitlines(keepends=True)
        i = 0
        while i < len(lines):
            m = fence.match(lines[i])
            source = source_attr.search(m[2]) if m else None
            if not source:
                i += 1
                continue
            end = next((j for j in range(i + 1, len(lines))
                        if lines[j].rstrip('\n') == m[1]), None)
            if end is None:
                sys.exit(f'solution_programs: {md.name}, line {i + 1}: '
                         f'the block of {source[1]} has no closing {m[1]}')
            if source[1] in found:
                sys.exit(f'solution_programs: {source[1]} is in the book twice')
            found[source[1]] = ''.join(lines[i + 1:end])
            i = end + 1
    return found

def extract():
    """Writes every program to its file, read-only (and executable, if it
    starts with "#!"), and the .gitignore that lists them."""
    found = programs()
    for rel, text in found.items():
        path = book / rel
        mode = 0o555 if text.startswith('#!') else 0o444
        data = text.encode()
        if path.exists() and path.read_bytes() == data:
            if path.stat().st_mode & 0o777 != mode:
                path.chmod(mode)
            continue
        if path.exists():
            path.chmod(0o644)
        path.write_bytes(data)
        path.chmod(mode)
    directories = sorted({(book / rel).parent for rel in found})
    for directory in directories:
        names = sorted(Path(rel).name for rel in found if (book / rel).parent == directory)
        ignore = directory / '.gitignore'
        text = ('# Made by tools/solution_programs.py: the programs written in the\n'
                '# solutions book itself, which it writes to these files.\n'
                + ''.join(f'/{name}\n' for name in names))
        if not ignore.exists() or ignore.read_text() != text:
            ignore.write_text(text)
    return found

if __name__ == '__main__':
    for rel in sorted(extract()):
        print(rel)
