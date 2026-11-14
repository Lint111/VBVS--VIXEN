# cx-rsbuiltins1-r

## STATUS

STOPPED: REFER-TO-ORCHESTRATOR — the af9dccb84 image lowering is present, but the
consumer-side render-system contract still does not lower or dispatch the system
body. The three declarations and the generated `ShadedRadiance` image plan are
committed, but completing L3 without a handwritten body/texture bridge would
violate R447 and the channel-only R877 shape.

## CHANGE

Committed as `83713eb2f` (`feat(vixen): declare built-in render-system vocabulary`):

- moved the VIXEN pin to kernel `af9dccb841f3c9aff8d9e4e3769ef5cae40ca588`;
- declared `core:shade-unlit`, `core:shade-cel`, and
  `core:shade-lambert-ggx` in `codegen/gpu-systems/`, with the required channel
  inputs and exactly one `ref ShadedRadiance` output;
- generated `RenderSystems.g.h`, `RenderSystems.glsl`, and `RenderSystems.g.json`.
  The plan fingerprint is `c826dfbebf3c2b60106e861ceea1a640e109fb22275df85cea663daa5ea860b9`;
  all three systems resolve `ShadedRadiance` to `Rgba16f`/`rgba16f`, storage +
  sampled, binding key `Radiance`, plan slot `2`;
- replaced `shadingMode`/`PARAM_SHADING_MODE` and profile constants with the
  generated `defaultRenderSystem` vocabulary index, preserving cel as the
  default and updating graph tests/capture hooks;
- regenerated the af9 VoxelDocument artifact and updated its three old field
  consumers. This was required because `RecipeSimd.g.hpp` now consumes the
  kernel's v4 reference fields;
- staged the render declarations out of the ordinary Gaia schedule input so the
  existing GPU-system codegen can still run. This is an incidental workaround,
  not the missing render runner.

The legacy `SpatialReuseShade.comp` body remains in place and currently selects
the profile index through a compatibility branch. It does not yet dispatch the
generated render-system body or write through the generated image entry. No
native parity result is claimed for this incomplete seam.

## REQUIRED SHAs

- Kernel provider: `af9dccb841f3c9aff8d9e4e3769ef5cae40ca588`
- Paired Undertow render-system selection: `87176988e0`
- VIXEN merge base: `c27282c48db63e1d8bb71ad5b3445b7423d43d3d`

`origin/wave/authoring-convergence` was already an ancestor; `git merge
--no-edit origin/wave/authoring-convergence` reported `Already up to date.`

## VERIFICATION

| Check | Result | Evidence |
|---|---|---|
| CodeGraph-first exploration | PASS | render-system/SpatialReuseShade query, then scoped fallback because no index was available |
| Kernel authoring rules | PASS | `kernel-authoring-rules/SKILL.md` read before declarations |
| `--render-systems` regeneration | PASS | queued `render-regen2`/`render-regen3`; log `1794639205-light-cx-rsbuiltins1-r:render-regen3.log` |
| Render-system codegen check | PASS | queued `codegen-render-check2`; log `1794638865-light-cx-rsbuiltins1-r:codegen-render-check2.log` |
| Fresh VIXEN build after af9/VoxelDocument recovery | PASS, 1162/1163 completed and final link succeeded | queued `build-after-voxel-regeneration`; log `1794639940-build-cx-rsbuiltins1-r:build-after-voxel-regeneration.log` (the repository still emits unrelated pre-existing deprecation/unused warnings) |
| Targeted RenderGraph tests | PASS: 10 executed, 10 passed | queued `rendergraph-targeted`; log `1794641241-test-cx-rsbuiltins1-r:rendergraph-targeted.log` |
| CPU span face == GPU fixture | NOT RUN | no generated body/dispatch fixture exists in the consumer |
| Native four-look parity | NOT RUN | generated body/dispatch seam is unavailable |
| Unlit full-screen capture | NOT RUN | same |
| 1080p shade timing before/after | NOT RUN | no valid generated before/after pass exists |
| Full RenderGraph suite | NOT RUN | the live queue became unusable before the final full-suite witness |

### Look-dev parity matrix

The required four-state capture comparison against the current SDI pass was not
run. The rows are intentionally `NOT RUN`, not inferred parity.

| Look-dev state | `core:shade-unlit` | `core:shade-cel` | `core:shade-lambert-ggx` |
|---|---|---|---|
| `midday` | NOT RUN | NOT RUN | NOT RUN |
| `overcast` | NOT RUN | NOT RUN | NOT RUN |
| `late-afternoon` | NOT RUN | NOT RUN | NOT RUN |
| `night-service` | NOT RUN | NOT RUN | NOT RUN |

### Shade-pass timing

No before/after timing was collected. The existing design reference is not a
measurement from this resume and is not presented as a witness.

## RECOVERY RECORD

1. The first fresh af9 build failed before target compilation because
   `RecipeSimd.g.hpp` required the newer `VoxelDocumentView` fields. Log:
   `1794639331-build-cx-rsbuiltins1-r:build-after-shader-fix.log`.
2. A documented recovery was completed: build the pinned kernel SDF generator
   from an isolated af9 source archive, run the targeted VoxelDocument tests with
   `UNDERTOW_ROOT=/home/liory/projects/undertow`, vendor the generated header,
   update the old field consumers, and rerun the VIXEN build. The targeted
   generator result was 43/43; log:
   `1794639893-test-cx-rsbuiltins1-r:voxel-generator-targeted.log`.
3. The unscoped generator run was 1494/1495 because its documented
   `UNDERTOW_ROOT` prerequisite was unset; the scoped retry passed. Log:
   `1794639730-test-cx-rsbuiltins1-r:voxel-generator-regenerate.log`.
4. The first render codegen check exposed the missing staged source directory;
   CMake was reconfigured and the documented stage target then made the check
   pass. Log: `1794638839-light-cx-rsbuiltins1-r:codegen-render-check.log`.
5. A probe to consume `Generated/RenderSystems.glsl` directly from
   `SpatialReuseShade.comp` failed in the shader compiler: the generated face
   contains its own `#version` and an output-entry parameter named `output`,
   which produced version/parser and reserved-word errors. The probe was
   reverted; log:
   `1794641509-build-cx-rsbuiltins1-r:generated-glsl-include-probe.log`.
6. The final queued codegen command was refused before payload execution because
   the live wrapper and payload core pins differ:
   `with-test-lock.sh` reported payload `60223493...` versus wrapper
   `c73b52c8...`, requesting `queue/build-core.sh`; exit 2, log:
   `1794641565-light-cx-rsbuiltins1-r:codegen-check.log`. The documented repair
   script is not installed under `/home/liory/.local/bin/queue/`, and the source
   queue checkout is outside this isolated worktree, so it could not be run
   without violating the worktree rule. No raw build/test command was used.

## STOPs / OPTIONS

The external contract must provide a supported render-system runner that lowers
the authored body to the GLSL compute face and C++ face, binds the generated
`Radiance` image plan, and lets the shade pass dispatch by catalogue index. The
current `--render-systems` module emits vocabulary/image metadata and output
writers, but not the body or dispatch stage. Options:

1. Extend the kernel/consumer runner to lower the `[Update]` body and consume the
   generated `ShadedRadiance` image plan; then resume L3 and run native parity.
2. Explicitly authorize a transitional VIXEN bridge, including its binding and
   parity semantics; this would be outside the current R447/R877 rulings.

## CONSOLIDATION ISSUES (non-facade deltas this lane needed)

- proposed: Render-system output channels need generated image lowering
- proposed: Pinned kernel migration requires manual opcode-overlay removal and regeneration
- proposed: Native lane setup should provision pinned Ninja before build admission
- proposed: Render-system vocabulary needs a generated body and dispatch face
- proposed: GPU-system codegen needs a declarative render-system exclusion boundary
- proposed: Kernel pin changes need automatic VoxelDocument vendoring
- proposed: Generated render-system GLSL needs an include-safe consumer face
- proposed: Live box queue core must reject stale wrapper state before admission
- proposed: VIXEN codegen witness should expose its repository-root invocation

The proposal inbox is committed in `.spt-proposals/cx-rsbuiltins1.jsonl`.
