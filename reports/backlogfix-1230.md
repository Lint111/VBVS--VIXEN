# Stored-body GPU investigation

## What reproduced

The laptop control used clean Undertow `17c2bb1bc5`, kernel `b1e477399faa` and
VIXEN `bec84e5ef`. The actual device was Microsoft Direct3D12 (NVIDIA GeForce
RTX 3060 Laptop GPU) via Dozen. The old fixture printed a software label even
for that device. The occlusion control read luma 11 at the target, the lit
pixel and the shadow-disabled target. The same laptop on the pre-install2
pairing read 11, 240 and 240 respectively. On ws the original pinned gate
passed. This is a backend-dependent regression in the published renderer.
The restored backlog inputs are unnecessary to reproduce it.

A valid primary hit reached the visibility wave. A shader probe saw a buffer
length of 0x2a66e, the correct 0x44524701 tag and pass zero. The two predicates
succeeded separately. The combined early return still left the mask zero.
Keeping two exits in the wave entry point restored masks 0xe, 0xf and 0xf.
The two guards still reject too-short and untagged input in that order.
These observations isolate a code generation sensitivity. They do not
identify a particular driver optimization.

The stored SDF tests also exposed false hits at the brick face. A missing
sample is 1e9, large enough to lose a small resident distance in the difference
used by a lowered mix. Explicit precise weights preserve that distance.
The laptop sphere coverage rose from 0.9628 to 1.0000 and the measured
widths changed from 215 and 241 to 176 and 232. The original thresholds apply.

## Cost

In the laptop occlusion control, vkCreateComputePipelines used 51.57 of
53.75 seconds. Queue-idle calls totaled 2.5 milliseconds. The 924-second
inverse-square case created four pipelines per image for 32 images, or
128 serial driver compilations on one CPU core. The fixture now starts
independent compilations together and keeps the programs for one test device.
Recipe edits use distinct snapshots and pipelines. All pictures, submissions,
readbacks and comparisons still run. No deadline or sleep controls the result.

Other repeated marches reuse programs by full shader bytes, push range and
pipeline flags within one fixture. Every render still allocates and writes
its own descriptors. Each of the four parity recipes gets a separate CTest
case with both renders, the bake counter, coverage and IoU checks. The
corpus checks remain active. This increases the stored-body suite from 64
to 67 cases.

## Verification

The renderer witnesses used the published Undertow and kernel heads above.
Neither speed pickup was part of these witnesses. All commands ran through
the global queue as backlogfix-1230. Evidence is under
`~/projects/undertow/.tmp/backlogfix-1230/diag/` on the respective machine.

- Laptop `rtxall.xml` covers the initial ten executables. All 64 passed.
  The 12 gpurender2b cases took at most 31.83 seconds each. Occlusion took
  24.83 seconds and reported 11, 75 and 75. Inverse-square took 28.81 seconds.
  Three cases in other suites exceeded the minute budget.
- Laptop `rtxgroupall.xml` replaces the four affected executable results after
  pipeline reuse and the corpus split. All 31 passed. Mip residency took
  16.81 seconds, B1 occlusion 21.16 seconds and the four parity recipes
  26.24 to 28.62 seconds each. Together with the 36 unaffected cases in
  `rtxall.xml`, the longest case took 52.76 seconds.
- Workstation `amdcompleteall.xml` covers all ten executables after the
  changes. All 67 passed, with a maximum of 8.38 seconds. The sorted test
  names match the combined laptop results. The GPU witness stayed enabled.
  During development it correctly rejected four newly parameterized cases
  as CPU tests. Registering their suite in GPU_TESTS fixed classification.

These CTest results cover the corrected VIXEN sources. The earlier Undertow
landing keys still select the original VIXEN revision.

## Consolidation issues

- proposed: Check for jq before starting laptop landing gates
- proposed: Include required tier and effort tags in worker proposal examples
- proposed: Provision provider siblings for an isolated speed pickup
- proposed: Preserve content-check progress after queue eviction
- proposed: Keep waiting jobs on a matching queue core
- proposed: Propagate native boot queue failures as infrastructure errors
- proposed: Report the selected device from the GPU test fixture
- proposed: Derive GPU registration for parameterized render tests
- proposed: Generate portable shader directory guards
- proposed: Check the native seed dependency during landing planning
