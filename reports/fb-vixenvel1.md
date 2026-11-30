# fb-vixenvel1: VIXEN native velocity

Lane `lane-fbvixenvel1`, base `5bec5dfca` (wave/authoring-convergence). Node: ws. Date: 2026-11-22.
Raw evidence: ws `~/codeman-cases/undertow/reports/fb-vixenvel1-evidence/`.

## 1. Where VIXEN native queue time goes (ws, 7 days, 11-15 to 11-22)

Source: the queue done log, 1,449 rows with `tokstep=vixen-native`; every job log was parsed
(`build-phases.tsv`, `gpu-phases.tsv`).

| Resource | Jobs | Wall |
|---|---|---|
| build | 674 | 85.1 h (22.0 h in 157 failed jobs) |
| gpu | 630 | 40.0 h |
| test, light | 144 | 2.8 h |

Causes, in hours per week:

1. **Compile and link inside ninja: about 43 h.** 21 h of it is in the 93 builds that started from
   a fresh clone, compiling what an older tree had already compiled. In one tree's `.ninja_log`,
   8,598 of 10,390 edge-seconds are `.obj` compiles.
2. **GPU test and capture processes: 37.7 h of test time in 40 h of gpu jobs**, 32.7 h of it in
   capture tests. Rendering is about a tenth of a capture process; see section 2.
3. **Around the build: 26 h outside `build.bat`** (clone, sync and tree verification over
   `/mnt/c`, provisioning, other commands of the job) **and 16 h in CMake configure** (266
   configures, 219 s on average).

## 2. Fix: one compute pipeline cache entry per pipeline (`32ac25a5e`)

A native look-dev capture process took 14.6 s on the vx12 witness. Its log timestamps give:
instance and device creation 0.09 s, graph compile 6.3 s, rendering 1.5 s, "Saving persistent
caches" 5.3 s, process exit and start 1.2 s.

The cache save and most of the compile were one file. `ComputePipelineCacher` kept the whole
driver `VkPipelineCache` as one blob: 404,781,740 bytes on ws, holding every recipe-spliced
shader variant any run had compiled (120 MB on 11-13). Each process read it (through a validated
payload copy), wrote it to the shared store after graph compile, and at exit wrote it to a
payload file, read that back, wrote the tree file and wrote the shared store again.

Now each compute pipeline is created with its own `VkPipelineCache`, seeded from
`<shared cache>/pipeline-cache/Device_<vendor>_<device>/compute/<ComputeKey>.bin` and stored
there right after creation when the bytes differ from what was loaded. The key is the pipeline's
content key, with no tree or process identity. There is no per-tree file and nothing to write at
exit. A cacher with no payload also removes the stale file an older format left, so each tree's
405 MB `ComputePipelineCacher.cache` goes away at its first clean exit.
`DescriptorSetLayoutCacher` returned "failed" for "nothing to persist", which made every exit log
"Some caches failed to save"; it returns the no-payload success now.

Same tree (`C:\vixen-native\fbvixenvel1`), same node, queued GPU jobs:

| | before (`5bec5dfca`) | after (`32ac25a5e`) |
|---|---|---|
| one capture process (4 angles), 3 runs | 15.2 / 13.9 / 13.4 s | 8.5 (empty store) / 4.7 / 5.1 s |
| graph compile | 6.4 to 7.0 s | 2.2 s |
| cache save at exit | 5.1 to 5.4 s | 0.2 to 0.6 s |
| rendering | 1.1 to 1.4 s | 1.2 to 1.5 s |
| 38 look-dev capture CTests, one at a time | 1,209 s | 628 s (first run), 543 s (second) |
| compute pipeline cache on disk | 405 MB per tree and 405 MB shared | 48 files, 9.6 MB shared |

Queue labels: `fb-vixenvel1:focused:lookdev-captures-before`,
`...:lookdev-capture-suite-serial-before`, `...-after`, `...-after-warm`.

Pixels: look-dev 16 of 16 equal the vx12 witness captures; GlyphSdf 19 of 20 equal vx12's
`glyphsdf-now.sha256`; all 137 PNGs of the capture root are byte-equal before and after
(`identity.sh`). The 20th GlyphSdf capture, `GlyphSdf.RtlProof.SubmitGuard`, fails in this tree
before and after the change for a base reason: its glyph cache is placed on the 9P capture root
and the atomic rename fails with error 87. opus-gputest1's unlanded `f16945056` addresses that.

Tests: `test_pipeline_cache_header` 22 of 22 (7 new: entry path carries no tree, an unchanged
entry is not rewritten even with an older timestamp, a blob for another driver is never stored, a
corrupt entry is rejected and replaced, eight concurrent writers publish one whole blob and leave
no temporary, the two no-payload cachers), `test_cache_codec` 12 of 12
(`fb-vixenvel1:focused:cashsystem-cache-tests`).

Exemplars: the entry store follows `SaveSharedPipelineCacheBlob` / `LoadSharedPipelineCacheBlob`
(`SharedPipelineCacheStore.cpp`), the no-payload rule follows `PipelineLayoutCacher`
(`pipeline_layout_cacher.cpp:105`). No mutex was added.

This supersedes opus-gputest1's unlanded `ce53f9087` (same two files; it skipped identical
rewrites but kept the load and a mutex).

## 3. Fix: the Windows compiler cache shares across trees, checked by content (`90891ae63`, `e5cc12a7b`)

`5bec5dfca` emptied `CCACHE_BASEDIR` because a common base_dir gave one tree another tree's object
after a header change (base-reds 141). Since then the shared `C:\ccache` showed 34 hits in 3,445
cacheable calls (1%).

Cause, from `ccache --inspect` of the manifest: in its default mode ccache 4.13.6 takes the include
list from the `#line` directives of `cl /E`, where a path is written with doubled backslashes. It
keeps that text, so the path never matches base_dir and stays the absolute path of the tree that
compiled first. In depend mode the list comes from `/showIncludes`; ccache makes those paths
relative to the build directory and hashes the content of the files in the compiling tree.

The launcher environment sets `CCACHE_BASEDIR`, `CCACHE_DEPEND=1` and `CCACHE_DIRECT=1` together,
removes the negating variables, and uses a key namespace so a manifest written before this can
never match.

Proof of soundness:
- Real command (`EditorDocumentModel.cpp`), isolated cache, trees winvel2 / vx12 / winvel2-warm:
  miss; changed-header tree miss with its own object; identical tree at a third path direct hit
  with a byte-equal object; changed-header tree again hit with its own object.
- `Native.CompilerCacheCrossTreeHazard` (real `cl.exe` and ccache through the shipped launcher
  environment): a tree whose header differs in content only, same size and an older timestamp,
  gets its own object; an identical tree at another path gets a hit; a header replaced in place by
  an older-dated file of the same size gives the new content; no lookup uses preprocessor mode.
  Run standalone on ws: passes. With `CCACHE_DEPEND` removed from the environment: fails
  (`fb-vixenvel1:focused:ccache-hazard-test`, `...-control-nodepend`).
- `Native.CompilerCacheShared` (launcher environment) passes standalone.

Before and after, fresh trees on ws (the queue grants the width, so compile work is given in
edge-seconds from `.ninja_log` as well as wall):

| | fresh tree before | second fresh tree | third fresh tree |
|---|---|---|---|
| commit | `5bec5dfca` | `dd62396d6` | `e5cc12a7b` |
| clone and sync | 660 s | about 120 s | about 180 s |
| job wall | 2,807 s | 2,252 s | 1,260 s |
| compiles served by the cache | 0 of 1,037 | 647 of 1,037 | 952 of 1,056 calls |
| compile edge-seconds | 7,406 (the populating build) | 3,196 | 2,308 |

Ninja wall of the third tree was 750 s against about 1,710 s for the fresh tree before (at the
widths the queue granted). The shared cache counted 34 hits in 3,445 calls before this work and
952 in the third tree's 1,056.

The third tree's objects came from the cache, so it is also the check that shared objects are the
right ones: in `C:\vixen-native\fbvixenvel1c` (`e5cc12a7b`) `Native.CompilerCacheShared`,
`Native.CompilerCacheOff` and `Native.CompilerCacheCrossTreeHazard` pass through CTest,
`RayQueryFeasibilityTest` passes 4 of 4 (including the base-reds 140 case), the 38 look-dev
capture tests pass, and all 137 capture PNGs are byte-equal to the base tree's and to the vx12
references (`fb-vixenvel1:focused:third-tree-cache-served-checks`).

The second tree missed 390 compiles for one reason, found by diffing ccache's hashed inputs:
ccache hashes whether each include directory exists, and
`<build>/application/main/generated/sdi` (an include directory of CashSystem, RenderGraph and the
application) was created only when an application first ran. `e5cc12a7b` creates it at configure
time.

Not shared, by design: a command line with a tree path in a define
(`-DX="C:/vixen-native/<lane>/..."`) keeps a per-tree key.

With a base_dir the compiler gets a relative source path, so `__FILE__` is relative.
`RayQueryFeasibilityTest` located shaders through `__FILE__` (base-reds 140); it takes
`VIXEN_SHADERS_DIR` now, like `test_uber_shader_splice` (`libraries/SVO/tests/CMakeLists.txt:836`).

## 4. Fix: the native checkout is a depth-1 clone (`30e6728b8`)

Timed on ws: copying the 447 MB pack onto the Windows drive took 300 s, the same clone at depth 1
took 22 s, and writing the 4,006 files took 106 s either way
(`fb-vixenvel1:focused:native-clone-timing`). The clone and each sync fetch use `--depth 1` over
`file://`. A shallow checkout cannot test ancestry, so sync checks instead that the checkout's
HEAD is still the commit the last sync left, then moves to the fetched tip. The launcher test has
two new cases (one commit in the checkout; a rewritten lane branch is followed) and passes 32 of
32 (`fb-vixenvel1:focused:native-launcher-test`).

## 5. Also fixed

`dd62396d6`: `UIRenderNode.cpp(727)` printed a `uint64_t` with `%u` (MSVC C4477, the only warning
in files this lane rebuilt). The cold Release build of the tip has 22 warnings, all in files this
lane did not change; the vx12 tree's last build has 23.

## 5b. Follow-ups after the controller's review (`07ffa0c07` .. `d3b173e72`)

- `d3b173e72` fix(cache): the look-dev capture runner fails the test when the capture process
  reports a failed cache save, so no cacher's save can fail unnoticed again
  (`test_run_lookdev_capture_args` covers both log lines). A sweep removes the temporaries of
  writers that no longer run (`<name>.tmp.<pid>.<stamp>.<seq>`, owner process gone) from the
  pipeline cache store, once per process; the first capture after the build removed the eight
  leaked `compute.bin.tmp.*` files (1.2 GB) on ws. This commit also records that `32ac25a5e`
  replaces lane-gputest1's `ce53f9087`.
- `07ffa0c07` test(build): two more hazard cases with the real compiler: a changed header reached
  through `<...>` and `/external:I`, and two trees compiled without `/showIncludes`. Both sound.
- `3555056c7` perf(cache): `ShaderModuleCacher` keeps no per-tree file. Its callers hand the SPIR-V
  in, and that SPIR-V comes from ShaderManagement's own cache, which is already one file per entry
  in the shared cache. The file only cost a rewrite at every exit and one `VkShaderModule` per
  stored entry at every start. `shader_hits=0 shader_misses=0` was not a cache that never hits:
  the counters are compiled out of non-benchmark builds, and the line now says `not-counted`.
- `067c80484` perf(native): a checkout already at the lane tip is scanned once and not moved.

Measured on ws (`fb-vixenvel1:focused:followup-checks`):

| | before | after |
|---|---|---|
| `vixen-native.sh prepare`, checkout already at the tip | 52 s (two scans, fetch, checkout, reset) | 9.3 to 10.5 s (one scan) |
| job wall of one 4-angle capture through `vixen-native.sh bat` | 47 s | 18 s |
| cache save at capture exit | 0.2 to 0.6 s | 0.1 s |
| per-tree runtime cache | `ShaderModuleCacher.cache` 9.4 MB and growing | no such file |

Checks at `d3b173e72`: native CTest `-R Native\.` 16 of 16 (the compiler cache tests with six
hazard cases, the launcher test with 34 cases, the capture runner test); `test_pipeline_cache_header`
24 of 24, `test_cache_codec` 12 of 12; the 38 look-dev capture tests pass and all 137 PNGs are
byte-equal to the base tree's; look-dev 16 of 16 and GlyphSdf 19 of 20 equal the vx12 references.
The serial capture set took 614 s in this run, against 543 s earlier: the GPU was shared with
other jobs (rendering took 2.5 to 4.2 s per process instead of 1.3 s), so that number does not
measure these commits.

## 5c. CMake configure (`19369a1bb`) and the launcher line count (`6e253110f`)

Configure was 16 h of the week. CMake's own profiler (`--profiling-format=google-trace`,
evidence `cfg-existing.json`, `cfg-empty.json`) on ws:

| | reconfigure, nothing changed | configure into an empty build directory |
|---|---|---|
| total | 96 s | 169 s |
| FetchContent sub-builds | 63 s | 107 s |
| try_compile / try_run | 8 s | 37 s |
| generate | 10 s | 7 s |
| everything else | about 15 s | about 18 s |

FetchContent generated, configured and built one small sub-project per dependency on every
configure (16 of them, 2.5 to 5.5 s each), also when nothing had to be fetched, and `build.bat`
configures before every build. Policy CMP0168 (CMake 3.30) makes FetchContent populate in the
CMake process and skip an already populated dependency. It was unset because the root
`cmake_minimum_required(VERSION 3.15..4.2 FATAL_ERROR)` is written with two dots: that is not a
version range, so every policy newer than 3.15 is unset at the root. `19369a1bb` sets CMP0168 in
`dependencies/CMakeLists.txt` only; the typo itself is left for its own lane, because fixing it
flips every policy up to 4.2 at once.

Same tree, queued (`fb-vixenvel1:focused:cmake-configure-direct-fetch`):

| | before | after |
|---|---|---|
| reconfigure of an unchanged tree | 84 s + 12 s generate | 22.6 / 20.5 s + 6.5 s generate |
| job wall of a configure-only call | 102 s | 47 to 51 s |

The first configure after the change re-populates the dependencies once (151 s), and the build
after it ran all 1,330 edges once because the dependency sources got new timestamps. Checks on
that build (`fb-vixenvel1:focused:direct-fetch-checks`): native CTest `-R Native\.` 16 of 16,
`test_pipeline_cache_header` 24 of 24, `test_cache_codec` 12 of 12, the 38 look-dev capture tests
pass, all 137 PNGs byte-equal to the base tree's, look-dev 16 of 16 and GlyphSdf 19 of 20 against
vx12. The node was at load 140 during that run (ws was unreachable over ssh twice), so its
1,275 s for the capture set is not a measurement.

`6e253110f` brings `tools/vixen-native.sh` back to its 484 lines (R903). The launcher test grew by
22 lines (four new cases); section 5d offsets them.

## 5d. The version-range typo (`5cec2a515`, `904900684`) and the shell line count (`8fd4857dc`)

`cmake_minimum_required(VERSION 3.15..4.2 FATAL_ERROR)` at the root had two dots. That is not
CMake's range syntax, so the root scope ran with the policies of 3.15 and the 109 policies
introduced after it were unset, while most subdirectories (three dots) ran with 4.2 policies.

`5cec2a515` makes every configure write `<build>/cmake-policies.txt`; `904900684` fixes the range.
Before and after of the same tree (evidence `policy/`):

| | before | after | why |
|---|---|---|---|
| policies | 96 NEW, 109 unset | 205 NEW | CMP0095 to CMP0204 except CMP0141 (the preset set it) |
| compile commands | | 1,030 of 1,041 identical; 11 gain `-D_MBCS` | CMP0204 (CMake 4.2): a character set is always defined for the MSVC ABI. The 11 are the 8 libunibreak sources and the 3 generated recipe services, the only compiled targets created in root-policy scope; the 254 units of the subdirectories already had it. None of the 11 uses `tchar.h`, `TCHAR` or `_T()`. A toy project gets `_MBCS` at policy version 4.2 and at none from 3.15 to 4.1 (`fb-vixenvel1:focused:cmake-mbcs-policy-bisect`). |
| `build.ninja` | | 77 added `codegen` phony aliases | CMP0171 (CMake 3.31): `codegen` is a built-in target, one alias per directory. No link line, flag line, custom command or dependency changed. |
| `CMakeCache.txt` | | no difference | |

No policy is pinned back to OLD: nothing that reaches a compiler or linker changed except the
neutral define. Checks on the build of `904900684` (`fb-vixenvel1:focused:policy-range-checks`):
native CTest `-R Native\.` 16 of 16, `test_pipeline_cache_header` 24 of 24, `test_cache_codec`
12 of 12, the 38 look-dev capture tests pass, all 137 PNGs byte-equal to the base tree's,
look-dev 16 of 16 and GlyphSdf 19 of 20 against vx12. The build log has no warning.

`8fd4857dc` removes the unreferenced one-off `VIXEN/perf-run-batch40.sh` (28 lines). The branch's
net shell line change against `5bec5dfca` is now -6.

## 6. Resident GPU capture host: measured, not built

After section 2 a capture process costs about 4.9 s: start 0.5 s, graph compile 2.2 s (0.7 s of it
run-time shader builds), rendering 1.3 s, exit 0.5 s, and about 1 s of process and CMake wrapper.
A resident host could remove about 3 to 3.5 s of that, roughly 7 h per week at last week's volume,
against about 20 h removed by section 2. It needs in-process reset of an application configured
through about 60 `getenv` calls, which puts the byte-identical captures at risk. Recommendation:
decide after cx-bootvel1's `ctest -j` tool lands; that takes most of the remaining wall without
touching the application.

## LANDABLE NOW

VIXEN `lane-fbvixenvel1`, in order:
- `32ac25a5e` perf(cache): per-pipeline compute pipeline cache entries. Checks: section 2.
- `90891ae63` perf(build): depend-mode shared compiler cache and hazard test. Checks: section 3.
- `30e6728b8` perf(native): depth-1 native checkout. Checks: section 4.
- `dd62396d6` fix(ui): frame counter format.
- `e5cc12a7b` perf(build): SDI include directory exists from configure time.
- `07ffa0c07`, `067c80484`, `3555056c7`, `d3b173e72`: the follow-ups of section 5b.
- `8fd4857dc` chore: dead shell removed. `5cec2a515` build: policy report. `904900684` fix(build):
  the root version range (section 5d).
- `6e253110f` refactor(native): launcher back at 484 lines. `19369a1bb` perf(build): FetchContent
  populates in process (section 5c).

After landing: existing native trees re-run CMake and compile once into the new cache namespace;
the whole-device blob `%LOCALAPPDATA%\VIXEN\cache\pipeline-cache\Device_*\compute.bin` and its
`compute.bin.tmp.*` files (1.6 GB on ws) can be deleted once no tree is on an older commit.

Not run in this lane: the full native CPU suite and the full GPU CTest (batch witness, per the lane
rules) and the lane preflight script (no kernel, undertow or launcher change).

## SPT DISPOSITION

No SPT task was assigned to this lane.

## CONSOLIDATION ISSUES

- Capture tests that rebase `VIXEN_CACHE_DIR` / `VIXEN_SHARED_CACHE_DIR` onto the capture root keep
  their pipeline entries, SPIR-V and glyph bakes on a per-job 9P directory: always cold, and the
  atomic rename fails with error 87 (SubmitGuard red in a fresh tree). opus-gputest1 `f16945056`.
- A `vixen-native.sh` call still spends about 10 s scanning the checkout's 4,006 tracked files over
  the Windows drive bridge. Removing it needs a change notification from the Windows side, or a
  scan by a Windows-side git with its own index file.
- A brand-new tree still fetches all 16 dependencies (about 107 s of its first configure). A
  per-pin shared source store removes that; it is cx-vxdeps1's item.
- The capability probe (`try_run`, 4.4 s) and the first-time compiler checks (32 s in an empty
  build directory) are the next configure costs.
- The suite runner does not forward `VIXEN_GPU_STOP_ON_FAILURE` through `vixen-native.sh`.
- box-queue master 28280b2 prints `with-test-lock.sh: line 18320: _gpu_powershell_path: command not
  found` every 30 s during a GPU job (the job still runs).
- box-queue: a deploy that rewrites `queue/with-test-lock.sh` in place made a queued waiter exit 2
  without a message (21:45 on 11-22); light and test jobs of a few seconds waited 20 to 30 minutes
  several times while the node was at 20-45% CPU. Sent to fb-velocity1.
