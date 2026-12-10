#!/usr/bin/env python3
"""Check (and optionally fix) unified-diff hunk line counts in xnu/*.patch files.

Editing a large hand-written patch (adding lines to a hunk) silently leaves the
`@@ -a,b +c,d @@` counts wrong; git apply then rejects the patch with a
corrupt-patch error. This recounts every hunk body and reports - or with --fix,
rewrites - the counts.

  tools/patch-hunks.py [--fix] [files...]

With no files, every xnu/patches*/*.patch is checked. The trailing "function
context" text of a hunk header is preserved.
"""
import glob
import os
import re
import sys

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
HUNK = re.compile(r'^@@ -(\d+)(?:,(\d+))? \+(\d+)(?:,(\d+))? @@(.*)$')


def check_file(path, fix=False):
    with open(path, 'r', errors='surrogateescape') as f:
        lines = f.read().split('\n')

    out = []
    errors = []
    i = 0
    while i < len(lines):
        m = HUNK.match(lines[i])
        if not m:
            out.append(lines[i])
            i += 1
            continue

        old_start, old_count, new_start, new_count = (
            int(m.group(1)), int(m.group(2) or 1), int(m.group(3)), int(m.group(4) or 1))
        tail = m.group(5)
        header_line = lines[i]
        body = []
        i += 1
        while i < len(lines):
            line = lines[i]
            if line.startswith('@@ ') or line.startswith('diff --git ') or line.startswith('Index: '):
                break
            body.append(line)
            i += 1
        # A patch file normally ends the hunk body before the next file's headers.
        old_actual = sum(1 for l in body if l[:1] in (' ', '-'))
        new_actual = sum(1 for l in body if l[:1] in (' ', '+'))
        if (old_actual, new_actual) != (old_count, new_count):
            errors.append('%s: %s -> old %d/%d new %d/%d'
                          % (path, header_line.strip(), old_count, old_actual, new_count, new_actual))
            if fix:
                header_line = '@@ -%d,%d +%d,%d @@%s' % (old_start, old_actual, new_start, new_actual, tail)
        out.append(header_line)
        out.extend(body)
    if fix and out != lines:
        with open(path, 'w', errors='surrogateescape') as f:
            f.write('\n'.join(out))
    return errors


def main(argv):
    fix = '--fix' in argv
    files = [a for a in argv if not a.startswith('-')]
    if not files:
        files = sorted(glob.glob(os.path.join(REPO_ROOT, 'xnu', 'patches*', '*.patch')))
    errors = []
    for path in files:
        errors.extend(check_file(path, fix))
    for e in errors:
        print(e)
    if errors and not fix:
        print('%d hunk(s) with wrong counts; re-run with --fix' % len(errors))
        return 1
    if fix:
        print('hunk counts rewritten in %d file(s)' % len({e.split(':')[0] for e in errors} or []))
        # Re-check after fixing.
        return 1 if any(check_file(p) for p in files) else 0
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
