## LANDABLE NOW

- Tip: `5c58109ae67834a0cde6488a5fe2bcc199e93869` (`fix(editor): witness material-backed lookdev states`); no push.
- Base: `6cd23e509a9d2b42317aa61eefb9811a041af823`; prerequisite `1823dad0773f3ad582cc07f095953b00e4f99f0b` was merged as `83d097f7a1fac429c2e000f2e92895caf49d4193`.
- PREFLIGHT: `PREFLIGHT lane-preflight-248f655d626c: green all-gates` (report: `/home/liory/codeman-cases/undertow/reports/lane-preflight-cli/20261117T153514Z-2489714/report.md`).
- Queued configure, target build, VIXEN producer build, final codegen (48/48), focused material-table gtest (2/2), and lane preflight passed.
- The editor pack now resolves standalone pack-local material rows when no frozen content-id table exists; the focused regression covers declaration-order mapping.

## RATCHET

- Before: 12,218 Python lines, ratchet `<=12218`.
- After: 11,889 Python lines, ratchet restored to the base `<=11901` (329 lines below the previous count).
- Removed dead `cx_edmat11_inversion_case.py` and `cx_edmat11_latency_witness.py`; compacted the existing editor witness without removing its AppFlow, presented-frame, grid, repeat, keyboard-row, or deterministic-environment checks.

## ACTIONS

The post-merge catalog was re-derived; IDs remain generated (no explicit values).

- Lookdev states: `SelectLookdevState0..3` = 62, 63, 64, 65; plain `Digit1..4` select them.
- View angles: `SelectViewAngle0..3` = 35, 36, 37, 38; `Shift+Digit1..4` select them.
- State labels: 62 midday, 63 late-afternoon, 64 overcast, 65 night-service.
- Angle labels: 35 three-quarter, 36 profile, 37 rear, 38 reverse-profile.

## THE GRID

Fixture: `/home/liory/codeman-cases/undertow/reports/cx-edmat11-evidence/default-1280-final/pack/` (`hull.vxd`, `materials.utdl`, `schemas.json`); no repository-owned fixture was used.

At 1280x720, all 16 cells had status text matching the requested state/angle, compile delta 0, undo depth 0->0, and the hull remained framed:

- Midday: warm/high-key lighting; three-quarter hash `17979162200180548760`, profile `7715434594225531`, rear `12139981673236475806`, reverse-profile `15660311619629310557`.
- Late-afternoon: warmer lower/side light; hashes `4966990658561353847`, `3131495532358062442`, `16904102767762468776`, `6293075664935884017`.
- Overcast: cool, broad, flat light; hashes `9080790941352189165`, `5668744832125488134`, `6018232312037851224`, `17791019932158097853`.
- Night-service: dark blue/black environment with a legible warm/brown pool on the hull; hashes `283633744501301873`, `5237174707474044914`, `2341097239141140055`, `16135059884979638463`.

The first cell repeated byte-identically (same hash `17979162200180548760`). The forwarded late-afternoon keyboard row used press/release through `appflow.input -> InputNode -> InputProfile`; all four status values matched, compile delta was 0, undo stayed unchanged, and its hashes exactly matched the direct row.

At 1920x1080 the four required corners also passed with compile delta 0, undo 0->0, and matching status: midday/three-quarter `11733890988409416694`, midday/reverse-profile `4509961503041899557`, night/three-quarter `17816316906015146412`, night/reverse-profile `1055318459182768462`.

All frames were inspected. The four names are visually distinguishable, the hull is framed at every tested angle, and no cell is blown out or unusably dark. Night is intentionally dark; the warm pool is present but subdued. The midday editor frame agrees with the declared warm-high midday lighting of `reports/lookdev-visual/captures-shadow-on/midday-angle-0.png`; the subjects are different, so this is a lighting-state comparison, not pixel identity.

Evidence:
- [1280 hull grid contact sheet](cx-edlook2-visual/editor-hull-grid-1280.png)
- 1280 report: `/home/liory/codeman-cases/undertow/reports/cx-edlook2-evidence/editor-hull-1280-final/report.json`
- 1920 report: `/home/liory/codeman-cases/undertow/reports/cx-edlook2-evidence/editor-hull-1920-corners/report.json`

## STILL WRONG

- The final editor log still reports repeated descriptor gatherer errors: `compute_desc_gatherer Binding 37 out of range (resourceArray_.size()=37)` and `shadow_visibility_wave_desc_gatherer Binding 29 out of range (resourceArray_.size()=27)`. They did not prevent the grid witness, but remain owner-triage findings.
- Material coverage is now present (`total=401 slot5=401 layer2=from base`) and the prior `FlattenError: unknown document default material 'core:emissive_trim'` is gone.

## STOPs

- HUD exact-base byte identity is not established. The queued current capture completed in the required environment with:
  - frame 5: `ff79c2329b133b5541635ce9389a46253ad3cca32eef9f538610a55b6e6e8d9e`
  - frame 45: `16770833a53d5bf7e2e4cda1ef10d07a8f4a9131ed8f534f04c45a57f62023ce`
  - frame 75: `2c610e729661be89cd17997fdc571f2c54bab5ff466c5657ea72b05d186ad47a`
- The only available comparison artifact was the older `cx-edmat15` capture from source wave `6444d7c2b`; `cmp` returned 1 for all three frames. Because that source is not the merged base `6cd23e509`, those differences are not a valid base delta. The exact `6cd23e509` same-environment HUD frames or an authorized base-binary rerun are still needed.

## REDS

- The first pre-fix 1280 witness was blank/purple and reported the missing-material FlattenError; this was fixed in product code and re-witnessed green.
- Queue scheduler retries were needed for a stalled light request and one terminated HUD request; the successful retries are recorded in the consolidation proposals.
- CodeGraph preflight was unavailable because this checkout has no `.codegraph` directory; this did not block the queued codegen/build/preflight witnesses.

## SPT DISPOSITION

- Proposal check passed: 2 entries in `.spt-proposals/cx-edlook2.jsonl`.

## CONSOLIDATION ISSUES (non-facade deltas this lane needed)

- proposed: Fresh VIXEN worktree requires manual Debug configure and FetchContent cache provisioning
- proposed: Queued light checks can disappear into bench-window drain

