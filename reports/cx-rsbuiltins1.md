# cx-rsbuiltins1

## STATUS

STOPPED: REFER-TO-ORCHESTRATOR — the required kernel render-channel output lowering is not present at the required provider SHA. The VIXEN lane cannot safely implement the three generated shade systems, remove `SpatialReuseShade`'s shading switch, or claim native parity without choosing how `ref ShadedRadiance` becomes the scene-radiance image.

This is not a baseline-red classification. The required VIXEN codegen baseline was recovered and is green after the documented pin migration. The stop is the missing producer/consumer contract needed to implement L3 declaratively.

## CHANGE

Completed and committed as independent pin-migration work:

- moved the VIXEN tracked kernel pin from `b7d846209a99ecfe4cfb2d281b9fc56a5969e399` to `2edc85cecac6ba52e03538dee0dc6b552bba1805`;
- removed the obsolete consumer `RecipeOpDeclarations.cs` overlay from the three recipe CodegenTool invocations because the pinned kernel now owns `DeclarePosition` and `InvokeRecipe`;
- regenerated `VIXEN/libraries/SVO/include/Recipe/generated/SdfOpCodes.g.h` with the queued `recipe_opcode_mirror_regen` target.

No L3 shading source was changed. `core:shade-unlit`, `core:shade-cel`, and `core:shade-lambert-ggx` were not declared; `SpatialReuseShade.comp`, `shadingMode`, `PARAM_SHADING_MODE`, and the hand-written switch remain unchanged. This is intentional: adding an extra `ref Texture2D<Rgba16f>` beside the required `ref ShadedRadiance` would be a hand-wired output path and would violate R877/R447 rather than solve the contract.

## REQUIRED KERNEL SHA

`2edc85cecac6ba52e03538dee0dc6b552bba1805` (`lane-rsderive1`).

The pinned provider's `--render-systems` module supplies stable vocabulary indices, channel-derived hit-payload IDs, `MaterialId` gathering, and the shared R554 argument order. Its eligible signature requires exactly one `ref ShadedRadiance` output. The existing VIXEN `GeneratedSystemStages` runner and `--gaia-gpu-schedule` path lower a `ref` struct as a storage-buffer descriptor; only `ref Texture2D<Rgba16f>` is lowered as a storage image. No generated plan or registry seam maps the `ShadedRadiance` channel to the frame's `Radiance` image.

## OWNER DECISION / OPTIONS

1. Extend the kernel/consumer generated contract so `ShadedRadiance` is an image-backed output channel. The manifest must identify its image form and radiance identity; the generated GLSL must emit the image output; the C++ span face and `GeneratedSystemStages` resource registry must consume the same plan. Then this lane can author the three bodies and complete the requested parity captures.
2. Explicitly authorize a transitional VIXEN bridge that adds a separate generated `ref Texture2D<Rgba16f>` output and treats `ref ShadedRadiance` as metadata/SSBO. This is not the R877 channel-only shape and requires an owner ruling against R447, so it was not invented here.

## VERIFICATION

| Check | Result | Evidence |
|---|---|---|
| CodeGraph-first source exploration | completed; no index was available, then `rg` fallback | query included `SpatialReuseShade` |
| Required authoring rules | read before declaration review | kernel-authoring-rules skill and authoritative Undertow copy |
| Visual pre-edit references | viewed | C16, S55, and three lighting iteration refs |
| WSL configure after pin | PASS | queued `cx-rsbuiltins1:configure-pin-wsl`, build tree `build/wsl` |
| VIXEN codegen after pin migration | PASS: 39/39 checks | queued `cx-rsbuiltins1:render-pin-codegen-check4` |
| Native unchanged-tree baseline build | PASS: 1369/1369 actions, exit 0 | queued `cx-rsbuiltins1:baseline-build`, base `c27282c48db6`, native log `.tmp/vixen-native/rsbuiltins1-build-20261113-230305.log` |
| Cel/GGX native four-state parity | NOT RUN — no L3 implementation | required native capture scope cannot be validly exercised |
| Unlit full-screen sanity | NOT RUN — no L3 implementation | same |
| CPU span == GPU fixture | NOT RUN — output channel lowering is missing | same |
| RenderGraph CPU/GPU suites | NOT RUN for L3 | no generated shade plan exists |
| Shade timing before/after | NOT RUN | no before/after implementation exists |

### Look-dev parity matrix

The required native comparison is against the current SDI shade pass, within the `[Relaxed]` tolerance. No generated L3 system exists in this lane, so every capture is intentionally **NOT RUN**.

| Look-dev state | `core:shade-unlit` | `core:shade-cel` | `core:shade-lambert-ggx` |
|---|---|---|---|
| `midday` | NOT RUN | NOT RUN | NOT RUN |
| `overcast` | NOT RUN | NOT RUN | NOT RUN |
| `late-afternoon` | NOT RUN | NOT RUN | NOT RUN |
| `night-service` | NOT RUN | NOT RUN | NOT RUN |

### Shade-pass timing

No before/after timing was collected because the L3 systems were not implemented. The existing design evidence records a 1080p SDI shade-pass reference of **1.35 ms**; an after measurement must be taken once the generated dispatch is available.

## RECOVERY RECORD

- `tools/vixen-native.sh prepare` was run through the queue and succeeded; it provisioned the missing pinned Ninja 1.13.1 tool into the lane-local native cache.
- The first queued codegen check exited 2 because `build/wsl/build.ninja` did not exist. The documented `cmake --preset vixen-wsl` configure was then run through the queue and succeeded with the required kernel SHA.
- The first pinned codegen check then failed at `VIXEN/codegen/RecipeOpDeclarations.cs(24)` because `DeclarePosition` was redeclared against the kernel-owned opcode. The overlay was removed from the CodegenTool inputs.
- The next check reported stale generated `SdfOpCodes.g.h`; the documented `recipe_opcode_mirror_regen` target was run through the queue, then the full 39-check gate passed.
- The unchanged-tree native baseline then completed all 1369 actions successfully (exit 0); this validates the pre-L3 build only and does not change the missing output-channel contract.

## CONSOLIDATION ISSUES (non-facade deltas this lane needed)

- proposed: Render-system output channels need generated image lowering
- proposed: Pinned kernel migration requires manual opcode-overlay removal and regeneration
- proposed: Native lane setup should provision pinned Ninja before build admission

SPT proposals were appended to `.spt-proposals/cx-rsbuiltins1.jsonl`.
