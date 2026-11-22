---
title: Native test suite velocity
aliases: [Native affected GPU runner]
tags: [feature, testing, velocity]
created: 2026-11-22
status: implementing
priority: high
hacknplan-task: null
hacknplan-design-element: null
---

# Native test suite velocity

**Objective:** Run the established affected GPU CTest set using the configured GPU resource slots, and let a full CPU run continue after failures.

**Requester:** cx-bootvel1 round 2/3

**Branch:** `lane-bootvel1-vx`

The assigned brief fixes the implementation: a tracked Windows batch tool invokes CTest with the configured `vixen-gpu-resources.json`, while each GPU test keeps its existing `RESOURCE_GROUPS gpu:1`. The slot count comes from that spec. The CPU suite stops early only when `VIXEN_CPU_STOP_ON_FAILURE=1`.

## Related code

- `tools/run-native-affected-gpu-suite.bat` — runs the same include/exclude set as the rt6 scratch witness without launching PowerShell or Python for CTest.
- `tools/run-native-affected-gpu-suite.sh` — derives the slot count from the configured resource spec and submits the Windows-native run to the GPU queue.
- `tools/run-native-cpu-suite.bat` — defaults to the full CPU list and continues after failures.
- `tools/vixen-native.sh` — forwards `VIXEN_CPU_STOP_ON_FAILURE` and the GPU slot count into the Windows environment.

## Acceptance

- The affected GPU selection matches the former `suite-affected.ps1` include/exclude filters.
- The tracked runner uses the build's resource spec and `-j` equal to its GPU slots.
- CPU failures do not stop the default full CPU run; setting `VIXEN_CPU_STOP_ON_FAILURE=1` opts into stopping.
- The same affected GPU set is measured before and after on the Windows-native driver.

HacknPlan is not connected in this environment; no task or design-element ID was assigned.
