#!/usr/bin/python3 -I
# Shoal's versions: the latest one (shoal/v16) is kept as files, and each
# earlier one as a delta, shoal/vN.delta, which turns version N+1 into
# version N, much as the "get" and "put" of Kernighan and Pike's "The UNIX
# Programming Environment" keep a file's history. A delta lists only the
# numbers of the lines it deletes, not their text, so the deltas are small:
# 16 of them take 58 kB, where copies of the versions took 165 files.
#
# The versions' directories, shoal/v0 to shoal/v15, are made from the deltas,
# and git ignores them. Read and edit them like any other files, and then
# store the edits in the deltas:
#
#   shoal_versions.py get     makes the directories of all the versions
#   shoal_versions.py put     stores the directories' contents in the deltas
#   shoal_versions.py check   checks that the deltas make the directories
#   shoal_versions.py ensure  does what tools/build.py does first (below)
#
# Never edit a delta: its line numbers come from comparing the directories.
# put rewrites only the deltas that changed: editing version 16 changes only
# v15.delta, and editing version 7 changes v7.delta and v6.delta. To add a
# version 17, copy shoal/v16 to shoal/v17, edit it, and run put, which makes
# v16.delta.
#
# tools/build.py and tools/check_examples.py run ensure(), which makes the
# directories that are missing, and remakes those whose deltas changed (after
# a "git pull", say) if they hold no edits. It warns about a directory with
# edits not yet put, and uses it as it is, so that a book built before put
# shows the edits. shoal/.versions.json records the deltas and directories
# that get or put last saw, to tell edits from changed deltas.
#
# A delta's format, like the ed commands of "diff -e": for each file that
# differs, a line "=== change PATH" followed by commands, "=== new PATH"
# followed by the file's lines, or "=== delete PATH". The commands are
# "N,Md" (delete lines N to M), "Na" (add lines after line N) and "N,Mc"
# (replace lines N to M), with ",M" left out when M is N, and they come
# from the end of the file to its start, so that each command's line
# numbers are those of the file before any command changed it. Added lines
# end with a line of a single "."; an added line that begins with "." or
# "\" gets an extra "." in front, and a file that doesn't end with a
# newline ends with the line "\ no newline at end of file".

import difflib
import hashlib
import json
import re
import sys
from pathlib import Path

shoal = Path(__file__).resolve().parent.parent / 'shoal'
state_file = shoal / '.versions.json'
# Files in a version's directory that aren't part of the version.
not_source = {'build', '__pycache__'}
no_newline = b'\\ no newline at end of file\n'

def version_numbers():
    numbers = {int(p.name[1:]) for p in shoal.glob('v*') if re.fullmatch(r'v\d+', p.name)
               and p.is_dir()}
    numbers |= {int(p.stem[1:]) for p in shoal.glob('v*.delta')}
    return sorted(numbers)

def read_tree(directory):
    """A version's files, as {relative path: bytes}."""
    files = {}
    for p in sorted(directory.rglob('*')):
        rel = p.relative_to(directory)
        if p.is_file() and not set(rel.parts) & not_source:
            files[rel.as_posix()] = p.read_bytes()
    return files

def write_tree(directory, files):
    """Makes directory hold files, leaving what isn't source (builds) alone."""
    for path in read_tree(directory) if directory.exists() else {}:
        if path not in files:
            (directory / path).unlink()
    for path, data in files.items():
        p = directory / path
        p.parent.mkdir(parents=True, exist_ok=True)
        if not p.exists() or p.read_bytes() != data:
            p.write_bytes(data)
    for p in sorted(directory.rglob('*'), key=lambda p: len(p.parts), reverse=True):
        if p.is_dir() and not any(p.iterdir()):
            p.rmdir()

def tree_hash(files):
    h = hashlib.sha256()
    for path, data in sorted(files.items()):
        h.update(path.encode() + b'\0' + hashlib.sha256(data).digest())
    return h.hexdigest()

def file_hash(path):
    return hashlib.sha256(path.read_bytes()).hexdigest() if path.exists() else None

def lines(data):
    return data.splitlines(keepends=True)

def body(text_lines):
    out = []
    for line in text_lines:
        if line.startswith((b'.', b'\\')):
            line = b'.' + line
        if not line.endswith(b'\n'):
            out += [line + b'\n', no_newline]
        else:
            out.append(line)
    return out + [b'.\n']

def make_delta(n, base, target):
    """The delta that turns base, version n+1's files, into target, version n's."""
    out = [f'# Shoal version {n}, as changes to version {n + 1}. Made by '
           f'tools/shoal_versions.py put; don\'t edit.\n'.encode()]
    for path in sorted(set(base) | set(target)):
        if path not in target:
            out.append(f'=== delete {path}\n'.encode())
        elif path not in base:
            out.append(f'=== new {path}\n'.encode())
            out += body(lines(target[path]))
        elif base[path] != target[path]:
            out.append(f'=== change {path}\n'.encode())
            a, b = lines(base[path]), lines(target[path])
            ops = difflib.SequenceMatcher(None, a, b, autojunk=False).get_opcodes()
            for tag, i1, i2, j1, j2 in reversed(ops):
                where = f'{i1 + 1}' if i2 == i1 + 1 else f'{i1 + 1},{i2}'
                if tag == 'delete':
                    out.append(f'{where}d\n'.encode())
                elif tag == 'insert':
                    out.append(f'{i1}a\n'.encode())
                    out += body(b[j1:j2])
                elif tag == 'replace':
                    out.append(f'{where}c\n'.encode())
                    out += body(b[j1:j2])
    return b''.join(out)

def apply_delta(delta, base, name):
    """Version n's files, from base, version n+1's, and delta, vn.delta."""
    files = dict(base)
    text = lines(delta)
    i = 0
    def error(message):
        sys.exit(f'shoal_versions: {name}, line {i + 1}: {message}')
    def read_body():
        nonlocal i
        out = []
        while True:
            if i >= len(text):
                error('added lines without the closing "."')
            line = text[i]
            i += 1
            if line == b'.\n':
                return out
            if line == no_newline:
                if not out:
                    error('"no newline" marker after no line')
                out[-1] = out[-1][:-1]
                continue
            out.append(line[1:] if line.startswith(b'.') else line)
    path = None
    while i < len(text):
        line = text[i]
        i += 1
        if line.startswith(b'#') and path is None:
            continue
        m = re.fullmatch(rb'=== (change|new|delete) (.+)\n', line)
        if m:
            kind, path = m[1].decode(), m[2].decode()
            if kind == 'delete':
                if path not in files:
                    error(f'deletes {path}, which version is missing')
                del files[path]
            elif kind == 'new':
                files[path] = b''.join(read_body())
            elif path not in files:
                error(f'changes {path}, which the version is missing')
            continue
        m = re.fullmatch(rb'(\d+)(?:,(\d+))?([acd])\n', line)
        if not m or path is None:
            error(f'not a command: {line!r}')
        first, last, command = int(m[1]), int(m[2] or m[1]), m[3]
        content = lines(files[path])
        if command == b'a':
            content[first:first] = read_body()
        elif command == b'c':
            content[first - 1:last] = read_body()
        else:
            del content[first - 1:last]
        files[path] = b''.join(content)
    return files

def versions_from_deltas():
    """Every version's files, as the latest version's directory and the deltas
    make them: {n: files}."""
    numbers = version_numbers()
    latest = numbers[-1]
    files = {latest: read_tree(shoal / f'v{latest}')}
    for n in reversed(numbers[:-1]):
        delta = shoal / f'v{n}.delta'
        if not delta.exists():
            sys.exit(f'shoal_versions: {delta} is missing; run "put" to make it')
        files[n] = apply_delta(delta.read_bytes(), files[n + 1], delta.name)
    return files

def load_state():
    return json.loads(state_file.read_text()) if state_file.exists() else {}

def save_state(state):
    state_file.write_text(json.dumps(state, indent=1, sort_keys=True) + '\n')

def record(state, n, files):
    state[f'v{n}'] = {'delta': file_hash(shoal / f'v{n}.delta'), 'tree': tree_hash(files)}

def write_gitignore(numbers):
    (shoal / '.gitignore').write_text(
        '# Made by tools/shoal_versions.py: the directories of the versions that\n'
        '# are kept as deltas, and the state of get and put.\n'
        + ''.join(f'/v{n}/\n' for n in numbers[:-1]) + '/.versions.json\n')

def get(force=False):
    """Makes the directories of all the versions from the deltas."""
    state = load_state()
    versions = versions_from_deltas()
    for n, files in sorted(versions.items())[:-1]:
        directory = shoal / f'v{n}'
        if directory.exists() and not force:
            current = tree_hash(read_tree(directory))
            saved = state.get(f'v{n}', {}).get('tree')
            if current not in (saved, tree_hash(files)):
                sys.exit(f'shoal_versions: shoal/v{n} has edits not yet put; '
                         'run "put" to keep them, or "get --force" to drop them')
        write_tree(directory, files)
        record(state, n, files)
    save_state(state)

def put(force=False):
    """Stores the versions' directories in the deltas."""
    numbers = version_numbers()
    state = load_state()
    for n in numbers[:-1]:
        delta = shoal / f'v{n}.delta'
        saved = state.get(f'v{n}', {}).get('delta')
        if delta.exists() and saved and file_hash(delta) != saved and not force:
            sys.exit(f'shoal_versions: {delta.name} changed since the last get '
                     f'(a pull?), so shoal/v{n} may be old; run "get" first')
        if not (shoal / f'v{n}').is_dir():
            sys.exit(f'shoal_versions: shoal/v{n} is missing; run "get" first')
    trees = {n: read_tree(shoal / f'v{n}') for n in numbers}
    for n in numbers[:-1]:
        delta = shoal / f'v{n}.delta'
        data = make_delta(n, trees[n + 1], trees[n])
        if not delta.exists() or delta.read_bytes() != data:
            delta.write_bytes(data)
            print(f'wrote {delta.relative_to(shoal.parent)}')
        record(state, n, trees[n])
    save_state(state)
    write_gitignore(numbers)

def check():
    """Whether every version's directory is what the deltas make."""
    ok = True
    for n, files in sorted(versions_from_deltas().items())[:-1]:
        directory = shoal / f'v{n}'
        if not directory.exists():
            print(f'shoal/v{n}: missing; run "get"')
            ok = False
        elif read_tree(directory) != files:
            print(f'shoal/v{n}: differs from what the deltas make; run "put" to store it')
            ok = False
    return ok

def ensure():
    """Makes the versions' directories ready for a build: makes the missing
    ones, remakes the unedited ones whose deltas changed, and warns about
    edits not yet put."""
    numbers = version_numbers()
    if len(numbers) < 2 or not any(shoal.glob('v*.delta')):
        return
    state = load_state()
    versions = None
    changed = False
    for n in numbers[:-1]:
        directory = shoal / f'v{n}'
        saved = state.get(f'v{n}', {})
        delta_changed = file_hash(shoal / f'v{n}.delta') != saved.get('delta')
        if directory.exists() and not delta_changed:
            if tree_hash(read_tree(directory)) != saved.get('tree'):
                print(f'note: shoal/v{n} has edits not yet stored in v{n}.delta '
                      '(tools/shoal_versions.py put)', file=sys.stderr)
            continue
        versions = versions or versions_from_deltas()
        if directory.exists():
            current = tree_hash(read_tree(directory))
            if current not in (saved.get('tree'), tree_hash(versions[n])):
                sys.exit(f'shoal_versions: shoal/v{n} has edits not yet put, and '
                         f'v{n}.delta changed since (a pull?); run "put --force" to '
                         'keep the edits, or "get --force" to take the delta')
        write_tree(directory, versions[n])
        record(state, n, versions[n])
        changed = True
    if changed:
        save_state(state)

if __name__ == '__main__':
    args = sys.argv[1:]
    force = '--force' in args
    args = [a for a in args if a != '--force']
    if args == ['get']:
        get(force)
    elif args == ['put']:
        put(force)
    elif args == ['ensure']:
        ensure()
    elif args == ['check']:
        sys.exit(0 if check() else 1)
    else:
        sys.exit('usage: shoal_versions.py get|put|check|ensure [--force]')
