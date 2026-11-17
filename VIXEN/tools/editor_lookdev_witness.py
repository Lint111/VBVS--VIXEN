#!/usr/bin/env python3
"""R872.4.1 editor look-dev witness.

The editor is driven only through its AppFlow channel. Direct action dispatches cover the complete
state/angle grid; one row is repeated through appflow.input so the generated InputProfile and the
real InputNode forwarding path are exercised as well. Every image is read after the frame presented
by the dispatch/input event, with no fixed settle delay.
"""

from __future__ import annotations

import argparse
import base64
import json
import os
import re
import socket
import subprocess
import tempfile
import time
from pathlib import Path

STATE_NAMES = ("midday", "late-afternoon", "overcast", "night-service")
ANGLE_NAMES = ("three-quarter", "profile", "rear", "reverse-profile")
FULL_FRAME = {"type": "fullFrame"}


class AppFlowSocketClient:
    """Small client for the editor-owned token-authenticated JSON-lines TCP channel."""

    def __init__(self, descriptor: Path, timeout: float = 240.0):
        self.descriptor = json.loads(descriptor.read_text(encoding="utf-8"))
        self.timeout = timeout
        self.serial = 0

    def call(self, method: str, params: dict | None = None) -> dict:
        self.serial += 1
        request = {"id": f"lookdev-{self.serial}", "method": method, "params": params or {},
                   "token": self.descriptor["token"]}
        with socket.create_connection((self.descriptor["host"], int(self.descriptor["port"])),
                                      timeout=self.timeout) as channel:
            channel.settimeout(self.timeout)
            channel.sendall((json.dumps(request, separators=(",", ":")) + "\n").encode("utf-8"))
            response = b""
            while b"\n" not in response:
                chunk = channel.recv(65536)
                if not chunk:
                    raise RuntimeError("AppFlow channel closed before returning a response")
                response += chunk
        envelope = json.loads(response.split(b"\n", 1)[0].decode("utf-8"))
        if not envelope.get("ok"):
            raise RuntimeError(envelope.get("error", "AppFlow channel request failed"))
        return envelope["result"]

    def list(self) -> dict:
        return self.call("appflow.list")

    def read(self) -> dict:
        return self.call("appflow.read")

    def dispatch(self, **params: dict) -> dict:
        return self.call("appflow.dispatch", params)

    def await_frame(self, **params: int | str) -> dict:
        translated = {}
        if "action_id" in params:
            translated["actionId"] = params["action_id"]
        if "after_frame" in params:
            translated["afterFrame"] = params["after_frame"]
        return self.call("appflow.await_frame", translated)

    def input(self, **event: str | list[str]) -> dict:
        return self.call("appflow.input", event)

    def readback(self, selection: dict, *, format: str, timeout_ms: int) -> dict:
        return self.call("appflow.readback", {"selection": selection, "format": format,
                                               "timeoutMs": timeout_ms})

    def quit(self) -> dict:
        return self.call("appflow.quit")


class LookdevWitness:
    def __init__(self, client: AppFlowSocketClient, out: Path, log_path: Path, width: int, height: int):
        self.client = client
        self.out = out
        self.log_path = log_path
        self.width = width
        self.height = height
        catalog = client.list()
        self.actions = {item["name"]: item for item in catalog["actions"]}
        self.chords = {(item["key"], tuple(item["mods"])): item for item in catalog["chords"]}
        self.rows: list[dict] = []
        self.catalog = catalog

    def read(self) -> dict:
        return self.client.read()

    def wait_action(self, reply: dict) -> dict:
        if reply["dispatchResult"]["name"] != "Ok":
            raise RuntimeError(f"dispatch was {reply['dispatchResult']['name']}")
        self.client.await_frame(action_id=reply["actionId"])
        return self.read()

    def action(self, name: str) -> dict:
        return self.wait_action(self.client.dispatch(actionId=self.actions[name]["id"], params={}))

    def chord(self, key: str, mods: list[str] | None = None) -> dict:
        return self.wait_action(self.client.dispatch(chord={"key": key, "mods": mods or []}))

    def forwarded_key(self, key: str, mods: list[str] | None = None) -> dict:
        # Keep press and release on separate presented frames.  A tap can enqueue both
        # events before the editor's InputNode samples the queue, which makes a number-row
        # binding an unreliable witness rather than the real forwarded-input path.
        press = self.client.input(kind="key", key=key, mods=mods or [], action="press")
        self.client.await_frame(after_frame=int(press["frame"]) + 1)
        release = self.client.input(kind="key", key=key, mods=mods or [], action="release")
        self.client.await_frame(after_frame=int(release["frame"]) + 1)
        return self.read()

    def capture(self, label: str, expected_state: str, expected_angle: str) -> dict:
        image = self.client.readback(FULL_FRAME, format="png", timeout_ms=60000)
        pixels = base64.b64decode(image["pixelsBase64"])
        path = self.out / f"{label}.png"
        path.write_bytes(pixels)
        state = self.read()
        row = {
            "label": label,
            "path": str(path),
            "width": int(image["width"]),
            "height": int(image["height"]),
            "hash": image["hash"],
            "frame": image["frame"],
            "expectedState": expected_state,
            "expectedAngle": expected_angle,
            "reportedState": state.get("lookdevState"),
            "reportedAngle": state.get("lookdevAngle"),
            "statusMatches": state.get("lookdevState") == expected_state and state.get("lookdevAngle") == expected_angle,
            "undoDepth": state["undoDepth"],
            "redoDepth": state["redoDepth"],
        }
        self.rows.append(row)
        return row

    def compile_count(self) -> int:
        text = self.log_path.read_text(encoding="utf-8", errors="replace")
        return len(re.findall(r"(?:Compile START|compile start|CompileImpl)", text, flags=re.IGNORECASE))

    def run_grid(self, corners_only: bool = False) -> dict:
        before_undo = self.read()["undoDepth"]
        compile_before = self.compile_count()
        cells = [(s, a) for s in range(4) for a in range(4)]
        if corners_only:
            cells = [(0, 0), (0, 3), (3, 0), (3, 3)]
        first = None
        repeat = None
        for state, angle in cells:
            state_read = self.action(f"SelectLookdevState{state}")
            angle_read = self.action(f"SelectViewAngle{angle}")
            self.action("FrameAsset")
            row = self.capture(f"{self.width}x{self.height}-s{state}-a{angle}", STATE_NAMES[state], ANGLE_NAMES[angle])
            row["stateDispatchReported"] = state_read.get("lookdevState") == STATE_NAMES[state]
            row["angleDispatchReported"] = angle_read.get("lookdevAngle") == ANGLE_NAMES[angle]
            if first is None:
                first = row
                # Repeat the same presented cell immediately, before another state, angle,
                # or camera operation can alter temporal renderer history.
                self.client.await_frame(after_frame=int(first["frame"]) + 1)
                repeat = self.capture(f"{self.width}x{self.height}-s0-a0-repeat",
                                      STATE_NAMES[0], ANGLE_NAMES[0])
        compile_after = self.compile_count()
        end_undo = self.read()["undoDepth"]
        assert first is not None and repeat is not None
        return {
            "resolution": [self.width, self.height],
            "cells": len(cells),
            "compileCountBefore": compile_before,
            "compileCountAfter": compile_after,
            "compileDelta": compile_after - compile_before,
            "undoDepthBefore": before_undo,
            "undoDepthAfter": end_undo,
            "repeatByteIdentical": first["hash"] == repeat["hash"] and
                Path(first["path"]).read_bytes() == Path(repeat["path"]).read_bytes(),
        }

    def run_forwarded_row(self) -> dict:
        state = 1
        rows = []
        before_undo = self.read()["undoDepth"]
        compile_before = self.compile_count()
        self.forwarded_key("Digit2")
        for angle in range(4):
            self.forwarded_key(f"Digit{angle + 1}", ["Shift"])
            self.forwarded_key("F")
            rows.append(self.capture(f"keyboard-{self.width}x{self.height}-s{state}-a{angle}",
                                     STATE_NAMES[state], ANGLE_NAMES[angle]))
        compile_after = self.compile_count()
        return {
            "state": STATE_NAMES[state],
            "cells": len(rows),
            "allStatusMatches": all(row["statusMatches"] for row in rows),
            "compileDelta": compile_after - compile_before,
            "undoDepthUnchanged": self.read()["undoDepth"] == before_undo,
            "dispatchPath": "appflow.input key press/release -> InputNode -> InputProfile",
        }


def run_session(args: argparse.Namespace, width: int, height: int, corners_only: bool) -> dict:
    out = args.out / f"{width}x{height}"
    out.mkdir(parents=True, exist_ok=True)
    descriptor = Path(tempfile.mkdtemp(prefix="vixen-editor-lookdev-")) / "session.json"
    environment = os.environ.copy()
    environment.pop("WAYLAND_DISPLAY", None)
    environment.update({
        "DISPLAY": ":0",
        "VIXEN_APPFLOW_DESCRIPTOR": str(descriptor),
        "VIXEN_WINDOW_WIDTH": str(width),
        "VIXEN_WINDOW_HEIGHT": str(height),
        "VIXEN_HDR_EXPOSURE_DT": "0.5",
        "VIXEN_HDR_EXPOSURE_SPEED_UP": "100",
        "VIXEN_HDR_EXPOSURE_SPEED_DOWN": "100",
        # The repeat gate compares raw PNG bytes.  Pin the meter and disable temporal AA so
        # that two captures of an unchanged cell measure the look, not exposure/history cadence.
        "VIXEN_HDR_EXPOSURE_FIXED": "1",
        "VIXEN_ANTI_ALIASING": "none",
        "VIXEN_EDITOR_DETERMINISTIC_LOOKDEV": "1",
        "VIXEN_EXIT_AFTER_FRAMES": "10000000",
    })
    log_path = out / "editor.log"
    with log_path.open("w", encoding="utf-8") as log:
        editor = subprocess.Popen([str(args.editor), str(args.document)], stdout=log,
                                  stderr=subprocess.STDOUT, env=environment)
        try:
            # A cold Dozen editor can compile the full production shader graph before publishing
            # its channel; the bound covers that documented first-run path, while the frame
            # witness itself still waits only on presented frames.
            deadline = time.monotonic() + 600
            while True:
                if editor.poll() is not None:
                    raise RuntimeError(f"editor exited before channel startup (exit {editor.returncode})")
                if time.monotonic() > deadline:
                    raise RuntimeError("editor did not publish its channel descriptor")
                try:
                    if descriptor.exists() and json.loads(descriptor.read_text(encoding="utf-8")):
                        break
                except (OSError, json.JSONDecodeError):
                    # The editor publishes the descriptor atomically from its render-thread setup;
                    # an observed path can briefly precede the complete JSON payload.
                    pass
                time.sleep(0.05)
            client = AppFlowSocketClient(descriptor, timeout=240)
            witness = LookdevWitness(client, out, log_path, width, height)
            if not {f"SelectLookdevState{i}" for i in range(4)} <= witness.actions.keys():
                raise RuntimeError("generated AppFlow catalog is missing look-dev state actions")
            if witness.chords.get(("Digit1", ())) is None or witness.chords.get(("Digit1", ("Shift",))) is None:
                raise RuntimeError("generated AppFlow catalog is missing plain/Shift number-row bindings")
            client.await_frame(after_frame=5)
            grid = witness.run_grid(corners_only=corners_only)
            keyboard = witness.run_forwarded_row() if not corners_only else None
            report = {
                "resolution": [width, height],
                "grid": grid,
                "keyboardRow": keyboard,
                "catalog": {
                    "states": {name: witness.actions[f"SelectLookdevState{i}"]["id"] for i, name in enumerate(STATE_NAMES)},
                    "angles": {name: witness.actions[f"SelectViewAngle{i}"]["id"] for i, name in enumerate(ANGLE_NAMES)},
                    "keys": [{"key": key, "mods": list(mods), "actionId": item["actionId"]}
                             for (key, mods), item in witness.chords.items()
                             if key in {"Digit1", "Digit2", "Digit3", "Digit4"}],
                },
                "rows": witness.rows,
            }
            (out / "witness.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
            client.quit()
            return report
        finally:
            if editor.poll() is None:
                editor.terminate()
                try:
                    editor.wait(timeout=15)
                except subprocess.TimeoutExpired:
                    editor.kill()
                    editor.wait(timeout=15)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--editor", required=True, type=Path)
    parser.add_argument("--document", required=True, type=Path)
    parser.add_argument("--out", required=True, type=Path)
    parser.add_argument("--resolution", choices=("all", "1280x720", "1920x1080"), default="all",
                        help="run one fresh-process resolution, or both (default)")
    args = parser.parse_args()
    args.out.mkdir(parents=True, exist_ok=True)
    report = {}
    if args.resolution in ("all", "1280x720"):
        report["1280x720"] = run_session(args, 1280, 720, corners_only=False)
    if args.resolution in ("all", "1920x1080"):
        report["1920x1080"] = run_session(args, 1920, 1080, corners_only=True)
    (args.out / "report.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(json.dumps(report, indent=2))
    checks = []
    for resolution, session in report.items():
        grid = session["grid"]
        checks.extend([
            grid["compileDelta"] == 0,
            grid["undoDepthBefore"] == grid["undoDepthAfter"],
            grid["repeatByteIdentical"],
            all(row["statusMatches"] for row in session["rows"]),
        ])
        if resolution == "1280x720":
            checks.append(session["keyboardRow"] is not None and session["keyboardRow"]["allStatusMatches"])
    return 0 if all(checks) else 1


if __name__ == "__main__":
    raise SystemExit(main())
