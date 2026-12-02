# cx-rsbuiltins1-r2

## STATUS

STOPPED: REFER-TO-ORCHESTRATOR — kernel `4c65c8d418f8aa147704e99624ec740623a68357` now emits the render-system body, image writer and catalogue dispatch, but this VIXEN graph has no declarative providers for the generated typed hit-payload, recipe-table and support-buffer bindings. Wiring those bindings by reinterpreting the legacy `HitRecord` or adding a texture/struct bridge would violate R447/R841.1. No native parity claim is made.

The requested report location was outside the assigned worktree (`~/codeman-cases/undertow/reports/`). This copy is committed at `reports/cx-rsbuiltins1-r2.md` in the assigned VIXEN worktree.

## CHANGE

- Moved the VIXEN kernel pin from `af9dccb84` to `4c65c8d418f8aa147704e99624ec740623a68357`.
- Removed the temporary GPU-system staging/exclusion target. Render declarations remain in the ordinary `gpu-systems/` source root; kernel classification now excludes eligible render updates from Gaia scheduling.
- Regenerated the render vocabulary from the pinned kernel. The generated plan fingerprint is `f405d96166a73544cf601afec1e98fa1ec32ed0679e7d0e66c8f6064908775e5`; each built-in has `ShadedRadiance` as an `Rgba16f`/`rgba16f` storage + sampled image at the generated `Radiance` slot (binding 2).
- Declared `core:shade-unlit`, `core:shade-cel` and `core:shade-lambert-ggx` in `codegen/gpu-systems/BuiltinShadeSystems.cs`. The generated GLSL contains the body, hit-payload/recipe/support loads, image writer, `<SYSTEM>_DISPATCH_ENTRY` faces and `RenderSystemDispatch`; the generated C++ header contains matching bodies, span writers and catalogue entries.
- Deleted the legacy `SpatialReuseShade` cel/GGX body, hue/band helpers and profile-index switch. The remaining composite pass uses a neutral hit-colour input until the generated Radiance image is wired by the missing provider seam; this is intentionally not presented as a completed render-system dispatch.
- Added the native carrier declarations required for the generated C++ header to compile. This is a hand-authored incidental workaround and is proposed for consolidation; it is not a substitute for generated channel ownership.

## REQUIRED SHAs

- Kernel: `4c65c8d418f8aa147704e99624ec740623a68357` (`lane-rsderive3`; previous consumer pin `af9dccb84`).
- Paired Undertow render-system selection: `87176988e0`.
- VIXEN wave merge: `origin/wave/authoring-convergence` fetched and merged; it was already up to date before the final witnesses.

## VERIFICATION

| Check | Result | Evidence |
|---|---|---|
| CodeGraph-first exploration | PASS | Render-system/SpatialReuseShade query ran first; this nested VIXEN worktree has no `.codegraph/index`, so scoped fallback inspection was used. |
| Kernel authoring rules | PASS | `kernel-authoring-rules/SKILL.md` was read before declaration edits. |
| Configure at new pin | PASS | Queued `cx-rsbuiltins1-r2:configure-4c65`; log `1794645666-build-cx-rsbuiltins1-r2:configure-4c65.log`. |
| Render-system regeneration | PASS | Queued `render-regen-4c65` and `render-body-regen`; logs `1794645682-build-cx-rsbuiltins1-r2:render-regen-4c65.log` and `1794646114-build-cx-rsbuiltins1-r2:render-body-regen.log`. |
| VIXEN codegen checks | PASS | 40 checks passed in queued `cx-rsbuiltins1-r2:codegen-check2`; log `1794646581-light-cx-rsbuiltins1-r2:codegen-check2.log`. |
| VixenApp build | PASS | Queued `cmake --build build/wsl --target VixenApp`; log `1794646592-build-cx-rsbuiltins1-r2:vixenapp-build.log`. Existing unrelated deprecation warning remains; no new warning was emitted by changed files. |
| Lighting layout targeted tests | PASS | 5/5 passed in queued `cx-rsbuiltins1-r2:lighting-targeted`; log `1794646790-test-cx-rsbuiltins1-r2:lighting-targeted.log`. |
| CPU span face == GPU fixture | NOT RUN in VIXEN | The generated kernel fixture is covered by the rsderive3 report, but VIXEN has no typed render-payload fixture/provider to exercise against its live graph. |
| Four look-dev native parity states | NOT RUN | No valid generated render-system graph dispatch exists yet. |
| Unlit full-screen capture | NOT RUN | Same missing provider/dispatch seam. |
| Every capture image opened and described | NOT RUN | No captures were produced. |
| RenderGraph CPU/GPU suites | PASS | Queued RenderGraph-labelled suite: 1490/1490 executed tests passed, 0 failed; 21 configured tests were skipped/disabled by the existing suite configuration. Log `1794646978-test-cx-rsbuiltins1-r2:rendergraph-full.log`. |
| Shade-pass 1080p timing | NOT RUN | There is no valid before/after generated shade pass to measure. |

### Look-dev parity matrix

| Look-dev state | `core:shade-unlit` | `core:shade-cel` | `core:shade-lambert-ggx` |
|---|---|---|---|
| Midday | NOT RUN | NOT RUN | NOT RUN |
| Overcast | NOT RUN | NOT RUN | NOT RUN |
| Late afternoon | NOT RUN | NOT RUN | NOT RUN |
| Night service | NOT RUN | NOT RUN | NOT RUN |

## RECOVERY / STOP RECORD

1. The first queued codegen check after deleting the old body failed because `SpatialReuseShade.comp` still called the removed `computeSelectedShade`; this was an implementation error, not a baseline classification. The call and remaining legacy helper block were removed.
2. The rerun regenerated/checked the ordinary source input and passed all 40 VIXEN codegen checks. The generated shader and current SpatialReuseShade both compile through the VIXEN shader compiler.
3. The queued VixenApp build passed, including `BuildRenderGraph.cpp` and `LightingConfigNode.cpp` consuming the generated catalogue.
4. The remaining blocker is evidenced by the generated output and current graph: `RenderSystems.glsl` declares binding 1 typed per-system hit payloads, binding 3 recipe tables, and typed support rows at bindings 0/4/5; VIXEN currently exposes only the legacy 64-byte `HitRecord` at binding 17, `LightingConfig` at binding 16, and no `RecipeTables` resource. Their layouts and bindings are not interchangeable. A consumer-side conversion buffer, hand-written shader body, or texture bridge would be outside the authorized R877/R447 contract.
5. Native boot/editor capture was not attempted because the brief identifies its register-row-59 producer hang and explicitly directs this lane to the look-dev/HUD offscreen path; those paths still require the missing generated provider/dispatch seam.

## STOPs / OPTIONS

The orchestrator must choose one of these contract-level options before this lane can truthfully complete L3:

1. Provide/land the VIXEN declarative channel-provider seam that materializes the generated hit-payload SSBO, recipe table, typed support buffers, catalogue `systemIndex`/extent and `Radiance` image binding from the generated plan fingerprint. Then this lane can wire the generated stage and run the requested captures.
2. Extend the kernel output with an include-safe face plus an explicit consumer binding contract for VIXEN's existing resources, if that is the intended migration shape.
3. Explicitly authorize a transitional conversion/texture bridge. This lane did not take that option because the brief forbids it under R447.

## CONSOLIDATION ISSUES (non-facade deltas this lane needed)

- proposed: VIXEN render-system consumers need declarative typed payload and support providers
- proposed: Generated C++ render faces need an owned native channel carrier contract
- proposed: Render-system regen should provision the pinned source-generator analyzer
- previously proposed in this lane: Render-system output channels need generated image lowering; Native lane setup should provision pinned Ninja; Pinned kernel migration requires manual opcode-overlay removal and regeneration; Render-system vocabulary needs a generated body and dispatch face; GPU-system codegen needs a declarative render-system exclusion boundary; Kernel pin changes need automatic VoxelDocument vendoring; Generated render-system GLSL needs an include-safe consumer face; Live box queue core must reject stale wrapper state before admission; VIXEN codegen witness should expose its repository-root invocation.
