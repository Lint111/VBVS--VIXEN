# qcre1 — R859 QC2/QC3 re-land

## STATUS

QC2/QC3 are re-landed on the current VIXEN, Undertow, and kernel bases. QC4 branches stayed out. The requested VIXEN and Undertow witnesses passed, but the save-digest native boot is blocked by the pinned launcher's older nested VIXEN pin; no after-digest was produced.

## SOURCE TIPS

- Lane bases: VIXEN `4a129b60e995007bc27d58f299632be71105b3e0`, Undertow `99dfc53efba04c915b7a9b7249574e671274b812`, kernel `67a1f49473cadc892019e96b6208f1e6c27f9ec4`.
- VIXEN implementation: `0a008b54183141a2903250a22367f60b05d9ab7a` (`lane-qcre1`; later VIXEN commits update this report only).
- Undertow: `74646cda14d908303d215869c8a8af9acfd81502` (`lane-qcre1`).
- Kernel: `0d59b5aab1d09a040b030c3d175ed9204e16de5f` (`lane-qcre1`).
- Native launcher pin used by the check: `dfe5808877a926587264a65516fdcf30f53b6591`; its nested VIXEN pin is `4a129b60e995007bc27d58f299632be71105b3e0`.

## RE-LANDED

- VIXEN QC2 module settings declarations, store, settings-record reader, and boot-time quality-profile selection.
- Undertow QC3 `RenderQuality` domain kind with `core:off`, `core:low`, `core:medium`, and `core:high`; the composed `vixen:` settings schema; `export-settings --profile`; authored scalar range checks; and corrected `core:default` lighting profile.
- Kernel QC3K settings-profile generation and both sides of the frozen-catalogue test merge.
- Undertow's VIXEN provider pin targets the assigned QC2 source commit. The native-boot graph now forwards `VIXEN_ROOT` as the wizard `vixen` variable.
- All new declarations remain on the canonical generated-kind path.

## WITNESSES

| Scope | Result |
|---|---|
| Kernel SG | 1,510 passed, 0 failed, 3 skipped. Log: `/home/liory/.local/state/undertow/undertow-box-logs/1795017712-test-qcre1:full:kernel-SG-CG.log` |
| Kernel CG | 3,903 passed, 0 failed, 2 skipped. Same paired log as SG. |
| VIXEN affected GPU set | 110/110 passed through `tools/vixen-native.sh --lane qcre1`. |
| VIXEN look-dev default profile | 16 captures byte-identical to committed shadow-on references. |
| VIXEN GlyphSdf default profile | 20/20 captures byte-identical to reference hashes. |
| VIXEN render settings | 9/9 CPU `RenderSettingsTest` cases passed. |
| VIXEN boot profile | The native boot selected and logged `core:medium`; the render-graph build logged the same selected profile. The module/domain config row selected installation features and the quality profile. |
| Undertow content codegen | Final recovery preflight writer: 249/249 artifacts, 0 stale, 0 failed, 0 skipped; authoring freshness 27/27; manifest freshness 1,247/1,247. Evidence: `/home/liory/codeman-cases/undertow/reports/lane-preflight-cli/20261118T213506Z-3539642/evidence/20261118T213509Z-3541069/content-codegen-write.log` and `freshness.log`. |
| Undertow managed Release build | Full `core/Undertow.sln` build passed with 0 warnings and 0 errors. Log: `/home/liory/.local/state/undertow/undertow-box-logs/1795031176-build-qcre1:undertow:managed-build-final.log`. The recovery preflight's downstream authoring and launcher gates also exited 0; its authoring build reported 0 warnings and 0 errors. |
| Action publication fixture recovery | After a transient queue-health timeout, queued `ActionPublicationTests` passed 33/33; the subsequent full writer passed `undertow-action-publication-fixture`. |
| Lane preflight | Run against Undertow `365d11ce52b1c88db80e763d10df6ad8287c9ee5`, kernel `0d59b5aab1d09a040b030c3d175ed9204e16de5f`, launcher `dfe5808877a926587264a65516fdcf30f53b6591`. Schema regeneration passed 2/2. Initial prebuild summary is `red check-schema-argument-ratchet`: the R418-owned committed codec is v184 while fresh schema generation produces v185. After the writer regenerated it in the temporary preflight tree, all 25 authoring prebuild gates passed. Full report: `/home/liory/codeman-cases/undertow/reports/lane-preflight-cli/20261118T213506Z-3539642/report.md`. |
| Save digest | Not produced; see the blocker below. |

After that preflight, Undertow advanced through SPT inbox commits and the native-boot `VIXEN_ROOT` forwarding fix. The patched graph was exercised and reached native provider preparation, where the launcher pin mismatch stopped it; the full lane preflight was not rerun on the final Undertow tip.

## R418 OUTPUTS

The writer and managed build materialized batch-owned provisional outputs for their witnesses. They were restored afterward and remain outside the lane commit, as required:

- `core/src/Undertow.Content/Codec.g.cs`
- `core/src/Undertow.Content/CodecHistory/lineage.json`
- `modpack/core/core.pack`
- `modpack/demo/demo.pack`
- `transpiled/ContentCodec.g.h`

The preflight's initial ratchet check runs before its own schema/content writer, so it observes the committed v184 codec against freshly regenerated v185. The subsequent authoring build sees the regenerated codec and passes all 25 prebuild gates.

The preflight also provisioned the merged kernel pin at `/home/liory/projects/Yeroket-Fantasy/.claude-worktrees/pin-de1bec9e702d` for the downstream authoring build. This was an automatic provider-root setup side effect and is recorded as a consolidation issue.

## SAVE-DIGEST STOP / OWNER ACTION

| Expected baseline digest | Observed digest | Status |
|---|---|---|
| `c0b5c3a108c2631e` | Not produced | Native boot stopped before build/boot; no comparison is claimed. |

The native-boot graph passed schema planning after the qcre1 `VIXEN_ROOT` propagation fix, then its `native-boot-stage` failed during provider preparation. The pinned launcher `dfe5808877a926587264a65516fdcf30f53b6591` requires VIXEN `4a129b60e995007bc27d58f299632be71105b3e0`, while the assigned QC2 worktree is `0a008b54183141a2903250a22367f60b05d9ab7a`. The provider resolver enforces that exact pin. Failure log: `/home/liory/projects/undertow/.claude/worktrees/qcre1/.tmp/qcre1-save-digest/launcher-native-boot/runs/20261118T220811-297591/prepare.log`.

**REFER-TO-ORCHESTRATOR:** assign a launcher worktree or provide an updated launcher pin whose nested VIXEN pin targets the QC2 source. Then rerun the native boot and save-digest witness. No launcher repository was assigned to this lane, and the pin was not bypassed.

Recovery attempts before this stop:

1. The first save-digest invocation exited before boot because the requested in-worktree `TMPDIR` directory did not exist. `mkdir -p` resolved the invocation setup.
2. The next invocation stopped in schema planning because `check-native-boot.sh` did not forward `VIXEN_ROOT` into the wizard graph. Undertow commit `74646cda14d908303d215869c8a8af9acfd81502` now forwards the `vixen` variable and documents the environment input.
3. With that fix, the graph planned successfully and reached provider preparation, where the pinned launcher/VIXEN mismatch above stopped it.

Recovery ladder: the invocation/scratch setup was repaired; schema regeneration and the complete content-codegen writer passed; the required native boot could not be isolated from the pin contract because it is the check that must consume the assigned QC2 VIXEN provider. The launcher pin needs an owner update or an assigned launcher worktree.

## OPEN QC2 WITNESSES

The earlier QC2 report's non-closure findings remain: pass-time equivalence within noise was not demonstrated; a live mid-run settings-change rebuild was not exercised; and the full 1,073-test RenderGraph GPU-by-name set was incomplete. This lane completed the requested affected GPU set and the 16 look-dev plus 20 GlyphSdf byte-identity checks.

## CONSOLIDATION ISSUES (non-facade deltas this lane needed)

- Kernel lane source update required an uncached Undertow API feed repack
- Authoring freshness dropped the composed VIXEN root
- Queued content-codegen writer retains light admission during nested builds
- Content-codegen check cannot admit its nested wizard from a light lease
- Lane preflight cannot select the assigned VIXEN lane
- Preflight checks the R418 codec before its own writer regenerates it
- Schema regeneration omitted the VIXEN graph variable
- Nested action fixtures surface transient box-queue health timeouts as content-codegen failures
- Lane preflight provisions a detached shared kernel pin checkout for downstream builds
- Native boot graph cannot infer the assigned VIXEN schema root for quality profiles
- Native boot check fails before staging when the caller scratch directory is absent
- vixen-native root inference bypassed the assigned Undertow worktree
- Native build-only action does not configure a fresh lane checkout
- Render settings schema drift was not regenerated before the native gate
- Native ctest requires a PowerShell command path
- Quality profile selector leaked into the effective settings hash
- Grouped CTest regex is fragile in the native GPU batch runner

Kernel proposals: none.
