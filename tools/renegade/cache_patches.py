#!/usr/bin/env python3
"""Semantic one-instruction patches for the dyld shared cache, after the pacstrip rewrite.

  cache_patches.py CACHE_DIR [--patch] [--only NAME] [--list]

pacstrip_cache.py rewrites the arm64e instructions of every cached image for a CPU without pointer
authentication. A few code paths still abort on states this port cannot avoid yet; the patches below
replace a single 32-bit instruction in an image's executable section.

Every patch records the unslid cache address it was verified at, the expected original word, the
replacement, and the UUID of the cache build (dyld_cache_header.uuid of the main file). The tool only
writes where the build, the image, the executable section and the original word all match, so a cache
from another iOS build (or one already patched) is skipped, never patched on a guess. A mismatch on the
recorded build is an error: the cache changed under a patch that is supposed to apply.

Default is check mode. --patch writes the words and refreshes the page hashes of the CodeDirectory of
every cache file that changed (pacstrip_cache.fix_signature), then verifies the signatures.
"""
import argparse
import bisect
import os
import struct
import sys
import uuid

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import pacstrip_cache as pc  # noqa: E402

NOP = 0xD503201F

PATCHES = (
    dict(
        name='ogl-push-surface-not-found',
        uuid='0f1ee332-35db-30f3-8f5f-bd4b954138d5',      # iOS 26.6.2 (23G90) cache
        image='/System/Library/Frameworks/QuartzCore.framework/QuartzCore',
        addr=0x183f0f21c,
        old=0xB4000B28,       # cbz x8, #0x183f0f380  (assert block)
        new=NOP,
        why='CA::OGL::Context::push_surface: a surface missing from the context\'s list hit the '
            '"found != slist->end ()" assert and aborted backboardd (swipe up from an app, the '
            'notification centre). Falling through is safe: the normal path reloads x8 at 0x183f0f220.',
    ),
)


def image_at(c, addr):
    """(executable VM address, path) of the cached image containing addr."""
    imgs = sorted(c.images())
    addrs = [a for a, _ in imgs]
    i = bisect.bisect_right(addrs, addr) - 1
    if i < 0:
        return None
    return imgs[i]


def in_code(c, img_addr, fn, off):
    """the executable section name of the image at img_addr that holds (fn, off), or None."""
    for f, start, end, name in c.image_code_ranges(img_addr):
        if f == fn and start <= off < end:
            return name
    return None


def state(c, p, cache_uuid):
    """('patch'|'patched'|'skip'|'error', message) for one patch on this cache."""
    if cache_uuid != p['uuid']:
        # another build: the address means nothing here, so never touch it (it may not even be mapped)
        t = c.translate(p['addr'], 4)
        if t and struct.unpack_from('<I', c.bufs[t[0]], t[1])[0] == p['new']:
            return 'skip', (f'cache {cache_uuid} is not the verified build {p["uuid"]}, '
                            f'but {p["addr"]:#x} already holds the replacement')
        return 'skip', f'cache {cache_uuid} is not the verified build {p["uuid"]}'
    img = image_at(c, p['addr'])
    if img is None:
        return 'error', f'{p["addr"]:#x} is not in any cached image'
    img_addr, img_path = img
    t = c.translate(p['addr'], 4)
    if t is None:
        return 'error', f'{p["addr"]:#x} is not in the cache'
    fn, off, prot = t
    word = struct.unpack_from('<I', c.bufs[fn], off)[0]
    sect = in_code(c, img_addr, fn, off)
    where = f'{fn} fileoff {off:#x} ({sect or "not in an executable section"})'
    if img_path != p['image'] or not prot & pc.PROT_EXEC or not sect:
        return 'error', f'{p["addr"]:#x} is not {p["image"]} code (got {img_path}, {where})'
    if word == p['new']:
        return 'patched', f'already patched in {where}'
    if word != p['old']:
        return 'error', f'{where} holds {word:#010x}, expected {p["old"]:#010x} on cache {p["uuid"]}'
    return 'patch', f'{where}: {word:#010x} -> {p["new"]:#010x}'


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    ap.add_argument('dir', nargs='?', help='dyld shared cache directory (main file + sub-caches)')
    ap.add_argument('--patch', action='store_true', help='write the patches (default: check only)')
    ap.add_argument('--only', action='append', metavar='NAME', help='only this patch (repeatable)')
    ap.add_argument('--list', action='store_true', help='print the patch table and exit')
    a = ap.parse_args()

    if a.list:
        for p in PATCHES:
            print(f"{p['name']}  (cache {p['uuid']})")
            print(f"  {p['image']} {p['addr']:#x}: {p['old']:#010x} -> {p['new']:#010x}")
            print(f"  {p['why']}")
        return 0
    if not a.dir:
        ap.error('a cache directory is required (or --list)')

    selected = [p for p in PATCHES if not a.only or p['name'] in a.only]
    if a.only:
        missing = set(a.only) - {p['name'] for p in selected}
        if missing:
            sys.exit(f'unknown patch: {", ".join(sorted(missing))} (cache_patches.py --list)')

    c = pc.Cache(a.dir)
    cache_uuid = str(uuid.UUID(bytes=bytes(c.bufs[c.main][0x58:0x68])))
    print(f'{a.dir}: cache {cache_uuid} ({len(c.files)} files)')

    todo, problems = {}, []
    for p in selected:
        kind, msg = state(c, p, cache_uuid)
        print(f'{kind.upper():7s} {p["name"]}: {msg}')
        if kind == 'patch':
            t = c.translate(p['addr'], 4)
            todo.setdefault(t[0], []).append((t[1], p))
        elif kind == 'error':
            problems.append(p['name'])
    for b in c.bufs.values():
        b.close()

    if problems:
        sys.exit(f'{len(problems)} patch(es) do not match cache {cache_uuid}: nothing written '
                 f'({", ".join(problems)})')
    if not todo:
        print('nothing to patch')
        return 0
    if not a.patch:
        print(f'check mode: {sum(len(v) for v in todo.values())} word(s) would change; --patch applies')
        return 0

    for fn, items in todo.items():
        path = os.path.join(a.dir, fn)
        pages = set()
        with open(path, 'r+b') as f:
            for off, p in items:
                f.seek(off)
                f.write(struct.pack('<I', p['new']))
                pages.add(off >> 12)
            f.flush()
            os.fsync(f.fileno())
        print(f'  {fn}: {len(items)} word(s) in {len(pages)} page(s)', end='')
        n, note = pc.fix_signature(path, pages)
        checked, bad = pc.verify_signature(path)
        print(f'; {n} page hash(es) updated ({note}); signature {checked} hashes, {bad} wrong')
        if bad:
            sys.exit(f'{fn}: {bad} page hashes still wrong')
    print(f'patched {sum(len(v) for v in todo.values())} word(s) in {len(todo)} cache file(s)')
    return 0


if __name__ == '__main__':
    sys.exit(main())
