# CI caching for the kernel and GPU workflows

`.github/workflows/xnu.yml` and `.github/workflows/gpu-metal.yml` both cache;
neither cache can change what the artifacts contain, because sources are always
re-patched from the repo and every cached object is keyed on its full input.

## xnu workflow: what is cached

1. **Host tools** (`hosttools-cache/hosttools.tgz`, ~0.9 MB): the files `build.sh`
   installs into `dxb/fakeroot` from Apple's `bootstrap_cmds` (mig/migcom),
   `dtrace` (ctfconvert/ctfmerge/ctfdump) and `AvailabilityVersions`
   (availability.pl). The workflow patches its copy of `build.sh` on a miss to write
   `hosttools.list` right after those three steps and before `xnu_headers`, so the
   tarball holds exactly those outputs. On a hit the tarball is unpacked into
   `dxb/fakeroot`; `build.sh` already skips each step when its output exists.
   - Key: `hosttools-<CACHE_VERSION>-<os>-<arch>-<Xcode version>-<DXB_SHA>-<MACOS_VERSION>`
   - Not cached on purpose: `xnu_headers`, libsyscall headers and `libfirehose_kernel`
     (they are generated from / link against the patched xnu), and the xnu source tree.
     `xnu/patches/*` only touch xnu sources, never the three repos above.
2. **ccache** (`.ccache`, max 2 GB, zstd): the XNU kernel C/C++ compiles. xnu's
   `makedefs/MakeInc.def` defines `KCC = $(CCACHE) $(CC)`, so the workflow just sets
   `CCACHE=ccache`. `$(CC)` is left alone because mig uses it. Assembly (`S_KCC`) and
   the link are not cached.
   - Key: `ccache-<CACHE_VERSION>-<os>-<Xcode>-<DXB_SHA>-<MACOS_VERSION>-<KERNEL_CONFIG>-<MACHINE_CONFIG>-<run_id>`
     with `restore-keys` on the same prefix without `run_id`, so a run with changed
     patches restores the newest previous cache and recompiles only changed files.
   - A new entry is saved only when the run had ccache misses (`dirty`), and also when
     the build failed (`-k` runs keep their partial progress).
   - Settings: `CCACHE_COMPILERCHECK=content` (hash the clang binary),
     `CCACHE_SLOPPINESS=include_file_mtime,include_file_ctime` (fresh checkouts have new
     mtimes; contents are still hashed). `time_macros` is not enabled, so files using
     `__DATE__`/`__TIME__` are never served stale. `ccache -s` is printed after the build.
   - `CCACHE_BASEDIR`/`CCACHE_NOHASHDIR` are deliberately unset: base_dir rewrote
     `__FILE__` to `../../../../../xnu/...` in the kernel. The runner workspace path is
     constant, so absolute paths in the hash cost nothing.

## GPU (Chlorophyll/Turnip) workflow

1. **Mesa 26.2.5 source** (`<GPU_METAL_WORK>/mesa-src-26.2.5`, ~35 MB): the pristine
   checkout `build-turnip.sh` clones `--shared` into `mesa-turnip26/mesa` before
   applying its patches. Key: `mesa-src-26.2.5`, saved once.
2. **Turnip ccache** (`<GPU_METAL_WORK>/.ccache`, max 3 GB): the ~1200 Mesa C/C++
   compiles of `libchlorophyll.dylib`/`libvulkan_freedreno.dylib`. Every run starts
   from an empty `$GPU_METAL_WORK`, so without this the whole driver is recompiled
   each time even when only one Mesa patch changed. `build-turnip.sh` puts `ccache`
   in front of `clang` in the meson cross file when it is installed
   (`gpu/metal-patches/turnip-ccache.patch` carries that edit, because `gpu/metal` is
   an archived read-only submodule), and the workflow sets the same `CCACHE_*`
   settings as the kernel one. ccache hashes the source and the compiler itself, so a
   changed patch recompiles only the files it touches; the link is not cached.
   - Key: `gpu-ccache-v1-<os>-<arch>-mesa-26.2.5-<run_id>` with `restore-keys` on the
     same prefix without `run_id`.
   - A new entry is saved only when the run had misses (`dirty`), including after a
     failed build, so partial progress is kept.
   - Expected effect: a no-change rebuild turns ~10 min of `ninja` into a cache replay
     plus the link; a one-file Mesa patch change only recompiles that file and whatever
     includes it.

## Busting caches

- Bump `CACHE_VERSION` in the workflow `env:` (invalidates both caches).
- Changing the Xcode version, `DXB_SHA` or `macos_version` changes the keys automatically.
- Delete a single entry: `gh cache list -R ry-diffusion/Bergamota`, then
  `gh cache delete <id>`.
- Entries for `ci-cache` or other branches are not visible to `main` (and vice versa),
  except that branches can read the default branch's caches.

## Is the kernel the same? (xnu)

Compared main run 39478166902 (no cache), cold run (1077 misses) and warm run
(1077/1077 hits): same size, same LC_UUID, same symbol table, and every byte outside
the `__CTF` section is identical. `__CTF` (ctfmerge output) differs between any two
builds, cached or not (main vs. a fresh build differs too), so
`SHA256SUMS` is not reproducible across runs with or without ccache.

## Timings (macos-14, xnu Build step; runner speed varies by about +-2 min)

| run | Build step |
|---|---|
| main, no cache (two samples) | 5:06, 7:23 |
| cold (empty caches, 1077 ccache misses) | 8:31 / 5:42 |
| warm (host tools hit, 1077/1077 ccache hits) | 4:43 / 3:22 |

A warm run still pays fixed costs that this change does not cache: KDK download and
install (~1 min), `xnu_headers` (~75 s), libsyscall headers, cloning xnu and the
network-fetching patch stage scripts.
