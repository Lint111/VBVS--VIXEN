#!/usr/bin/env python3
"""Drive the editor look-dev grid through AppFlow and read presented frames."""
from __future__ import annotations
import argparse
import base64
import json
import os
import re
import socket
import statistics
import struct
import subprocess
import tempfile
import time
import zlib
from pathlib import Path
STATE_NAMES, ANGLE_NAMES = (("midday", "late-afternoon", "overcast", "night-service"), ("three-quarter", "profile", "rear", "reverse-profile"))
NON_BACKGROUND_THRESHOLD, NON_EMPTY_PIXEL_MINIMUM = 24, 256
def non_background_pixels(path: Path, state: dict, threshold: int = NON_BACKGROUND_THRESHOLD) -> int:
    """Count pixels in the reported viewport that differ materially from its border."""
    data = path.read_bytes()
    if data[:8] != b"\x89PNG\r\n\x1a\n":
        raise RuntimeError(f"{path} is not a PNG")
    position, compressed, width = 8, bytearray(), None; height = depth = color = interlace = None
    while position < len(data):
        size = struct.unpack(">I", data[position:position + 4])[0]
        kind, payload = data[position + 4:position + 8], data[position + 8:position + 8 + size]
        position += size + 12
        if kind == b"IHDR":
            width, height, depth, color, _, _, interlace = struct.unpack(">IIBBBBB", payload)
            if depth != 8 or color not in (2, 6) or interlace != 0: raise RuntimeError(f"unsupported PNG format in {path}")
        elif kind == b"IDAT":
            compressed.extend(payload)
        elif kind == b"IEND":
            break
    if width is None or height is None:
        raise RuntimeError(f"PNG has no IHDR: {path}")
    bytes_per_pixel, stride = (3 if color == 2 else 4), width * (3 if color == 2 else 4)
    raw, rows, previous, position = zlib.decompress(compressed), [], bytearray(stride), 0
    for _ in range(height):
        filter_type, row = raw[position], bytearray(raw[position + 1:position + 1 + stride])
        position += stride + 1
        for index in range(stride):
            left = row[index - bytes_per_pixel] if index >= bytes_per_pixel else 0
            up, upper_left = previous[index], previous[index - bytes_per_pixel] if index >= bytes_per_pixel else 0
            if filter_type == 1: row[index] = (row[index] + left) & 255
            elif filter_type == 2: row[index] = (row[index] + up) & 255
            elif filter_type == 3: row[index] = (row[index] + (left + up) // 2) & 255
            elif filter_type == 4:
                estimate = left + up - upper_left
                distances = (abs(estimate - left), abs(estimate - up), abs(estimate - upper_left))
                row[index] = (row[index] + (left, up, upper_left)[distances.index(min(distances))]) & 255
            elif filter_type != 0: raise RuntimeError(f"unsupported PNG filter {filter_type} in {path}")
        rows.append(row)
        previous = row
    viewport = state.get("panelLayout", {}).get("viewport", {})
    left = max(0, min(width - 1, int(viewport.get("left", 0))))
    top = max(0, min(height - 1, int(viewport.get("top", 0))))
    right = max(left + 1, min(width, int(viewport.get("left", 0) + viewport.get("width", width))))
    bottom = max(top + 1, min(height, int(viewport.get("top", 0) + viewport.get("height", height))))
    inset = min(2, max(0, (right - left - 1) // 2), max(0, (bottom - top - 1) // 2))
    left, top, right, bottom = left + inset, top + inset, right - inset, bottom - inset
    border = ([rows[top][x * bytes_per_pixel:x * bytes_per_pixel + 3] for x in range(left, right)] +
              [rows[bottom - 1][x * bytes_per_pixel:x * bytes_per_pixel + 3] for x in range(left, right)] +
              [rows[y][left * bytes_per_pixel:left * bytes_per_pixel + 3] for y in range(top + 1, bottom - 1)] +
              [rows[y][(right - 1) * bytes_per_pixel:(right - 1) * bytes_per_pixel + 3]
               for y in range(top + 1, bottom - 1)])
    background = tuple(int(statistics.median(channel)) for channel in zip(*border))
    return sum(max(abs(row[x * bytes_per_pixel + index] - background[index]) for index in range(3)) > threshold
               for row in rows[top:bottom] for x in range(left, right))
class AppFlowSocketClient:
    """Client for the editor-owned token-authenticated JSON-lines TCP channel."""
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
            channel.sendall((json.dumps(request, separators=(",", ":")) + "\n").encode())
            response = b""
            while b"\n" not in response:
                chunk = channel.recv(65536)
                if not chunk:
                    raise RuntimeError("AppFlow channel closed before returning a response")
                response += chunk
        envelope = json.loads(response.split(b"\n", 1)[0].decode())
        if not envelope.get("ok"):
            raise RuntimeError(envelope.get("error", "AppFlow channel request failed"))
        return envelope["result"]
    def list(self) -> dict: return self.call("appflow.list")
    def read(self) -> dict: return self.call("appflow.read")
    def dispatch(self, **params: dict) -> dict: return self.call("appflow.dispatch", params)
    def await_frame(self, **params: int | str) -> dict:
        names = {"action_id": "actionId", "after_frame": "afterFrame"}
        return self.call("appflow.await_frame", {names[k]: v for k, v in params.items()})
    def input(self, **event: str | list[str]) -> dict: return self.call("appflow.input", event)
    def readback(self, selection: dict, *, format: str, timeout_ms: int) -> dict:
        return self.call("appflow.readback", {"selection": selection, "format": format,
                                               "timeoutMs": timeout_ms})
    def quit(self) -> dict: return self.call("appflow.quit")
class LookdevWitness:
    def __init__(self, client: AppFlowSocketClient, out: Path, log_path: Path, width: int, height: int,
                 require_non_empty: bool = False):
        self.client, self.out, self.log_path = client, out, log_path
        self.width, self.height = width, height
        self.require_non_empty = require_non_empty
        catalog = client.list()
        self.actions = {item["name"]: item for item in catalog["actions"]}
        self.chords = {(item["key"], tuple(item["mods"])): item for item in catalog["chords"]}
        self.rows: list[dict] = []
    def read(self) -> dict: return self.client.read()
    def action(self, name: str) -> dict:
        reply = self.client.dispatch(actionId=self.actions[name]["id"], params={})
        if reply["dispatchResult"]["name"] != "Ok":
            raise RuntimeError(f"dispatch was {reply['dispatchResult']['name']}")
        self.client.await_frame(action_id=reply["actionId"])
        return self.read()
    def forwarded_key(self, key: str, mods: list[str] | None = None) -> dict:
        mods = mods or []
        press = self.client.input(kind="key", key=key, mods=mods, action="press")
        self.client.await_frame(after_frame=int(press["frame"]) + 1)
        release = self.client.input(kind="key", key=key, mods=mods, action="release")
        self.client.await_frame(after_frame=int(release["frame"]) + 1)
        return self.read()
    def capture(self, label: str, expected_state: str, expected_angle: str) -> dict:
        image = self.client.readback({"type": "fullFrame"}, format="png", timeout_ms=60000)
        path = self.out / f"{label}.png"
        path.write_bytes(base64.b64decode(image["pixelsBase64"]))
        state = self.read()
        non_background = non_background_pixels(path, state)
        row = {"label": label, "path": str(path), "width": int(image["width"]),
               "height": int(image["height"]), "hash": image["hash"], "frame": image["frame"],
               "expectedState": expected_state, "expectedAngle": expected_angle,
               "reportedState": state.get("lookdevState"), "reportedAngle": state.get("lookdevAngle"),
               "statusMatches": state.get("lookdevState") == expected_state and
                                state.get("lookdevAngle") == expected_angle,
               "undoDepth": state["undoDepth"], "redoDepth": state["redoDepth"],
               "nonBackgroundPixels": non_background, "viewportNonEmpty": non_background > NON_EMPTY_PIXEL_MINIMUM}
        self.rows.append(row)
        return row
    def compile_count(self) -> int:
        return len(re.findall(r"(?:Compile START|compile start|CompileImpl)",
                              self.log_path.read_text(encoding="utf-8", errors="replace"), re.I))
    def run_grid(self, corners_only: bool = False) -> dict:
        before_undo, compile_before = self.read()["undoDepth"], self.compile_count()
        cells = [(s, a) for s in range(4) for a in range(4)]
        if corners_only:
            cells = [(0, 0), (0, 3), (3, 0), (3, 3)]
        first = repeat = None
        for state, angle in cells:
            state_read = self.action(f"SelectLookdevState{state}")
            angle_read = self.action(f"SelectViewAngle{angle}")
            self.action("FrameAsset")
            row = self.capture(f"{self.width}x{self.height}-s{state}-a{angle}",
                               STATE_NAMES[state], ANGLE_NAMES[angle])
            row["stateDispatchReported"] = state_read.get("lookdevState") == STATE_NAMES[state]
            row["angleDispatchReported"] = angle_read.get("lookdevAngle") == ANGLE_NAMES[angle]
            if first is None:
                first = row
                self.client.await_frame(after_frame=int(first["frame"]) + 1)
                repeat = self.capture(f"{self.width}x{self.height}-s0-a0-repeat",
                                      STATE_NAMES[0], ANGLE_NAMES[0])
        compile_after, end_undo = self.compile_count(), self.read()["undoDepth"]
        assert first is not None and repeat is not None
        return {"resolution": [self.width, self.height], "cells": len(cells),
                "compileCountBefore": compile_before, "compileCountAfter": compile_after,
                "compileDelta": compile_after - compile_before, "undoDepthBefore": before_undo,
                "undoDepthAfter": end_undo, "repeatByteIdentical":
                    first["hash"] == repeat["hash"] and Path(first["path"]).read_bytes() ==
                    Path(repeat["path"]).read_bytes(),
                "nonEmptyViewport": (not self.require_non_empty or
                                      all(row["viewportNonEmpty"] for row in self.rows))}
    def run_forwarded_row(self) -> dict:
        before_undo, compile_before = self.read()["undoDepth"], self.compile_count()
        self.forwarded_key("Digit2")
        rows = []
        for angle in range(4):
            self.forwarded_key(f"Digit{angle + 1}", ["Shift"])
            self.forwarded_key("F")
            rows.append(self.capture(f"keyboard-{self.width}x{self.height}-s1-a{angle}",
                                     STATE_NAMES[1], ANGLE_NAMES[angle]))
        return {"state": STATE_NAMES[1], "cells": len(rows),
                "allStatusMatches": all(row["statusMatches"] for row in rows),
                "compileDelta": self.compile_count() - compile_before,
                "undoDepthUnchanged": self.read()["undoDepth"] == before_undo,
                "dispatchPath": "appflow.input key press/release -> InputNode -> InputProfile"}
def run_session(args: argparse.Namespace, width: int, height: int, corners_only: bool) -> dict:
    out = args.out / f"{width}x{height}"
    out.mkdir(parents=True, exist_ok=True)
    descriptor = args.descriptor or (Path(tempfile.mkdtemp(prefix="vixen-editor-lookdev-")) / "session.json"); descriptor.unlink(missing_ok=True)
    environment = os.environ.copy()
    environment.pop("WAYLAND_DISPLAY", None)
    environment.update({"DISPLAY": ":0", "VIXEN_APPFLOW_DESCRIPTOR": os.environ.get("VIXEN_APPFLOW_DESCRIPTOR_NATIVE", str(descriptor)), "WSLENV": f"{os.environ.get('WSLENV', '')}:VIXEN_APPFLOW_DESCRIPTOR:VIXEN_WINDOW_WIDTH:VIXEN_WINDOW_HEIGHT:VIXEN_HDR_EXPOSURE_DT:VIXEN_HDR_EXPOSURE_SPEED_UP:VIXEN_HDR_EXPOSURE_SPEED_DOWN:VIXEN_HDR_EXPOSURE_FIXED:VIXEN_ANTI_ALIASING:VIXEN_EDITOR_DETERMINISTIC_LOOKDEV:VIXEN_EXIT_AFTER_FRAMES", "VIXEN_WINDOW_WIDTH": str(width), "VIXEN_WINDOW_HEIGHT": str(height),
                        "VIXEN_HDR_EXPOSURE_DT": "0.5", "VIXEN_HDR_EXPOSURE_SPEED_UP": "100", "VIXEN_HDR_EXPOSURE_SPEED_DOWN": "100", "VIXEN_HDR_EXPOSURE_FIXED": "1",
                        "VIXEN_ANTI_ALIASING": "none", "VIXEN_EDITOR_DETERMINISTIC_LOOKDEV": "1", "VIXEN_EXIT_AFTER_FRAMES": "10000000"})
    log_path = out / "editor.log"
    with log_path.open("w", encoding="utf-8") as log:
        editor = subprocess.Popen([str(args.editor), str(args.document)], stdout=log,
                                  stderr=subprocess.STDOUT, env=environment)
        try:
            deadline = time.monotonic() + 600
            while not descriptor.exists():
                if editor.poll() is not None: raise RuntimeError(f"editor exited before channel startup (exit {editor.returncode})")
                if time.monotonic() > deadline: raise RuntimeError("editor did not publish its channel descriptor")
                time.sleep(0.05)
            client = AppFlowSocketClient(descriptor)
            witness = LookdevWitness(client, out, log_path, width, height, args.require_non_empty)
            if not {f"SelectLookdevState{i}" for i in range(4)} <= witness.actions.keys():
                raise RuntimeError("generated AppFlow catalog is missing look-dev state actions")
            if not all(witness.chords.get(("Digit1", mods)) for mods in ((), ("Shift",))):
                raise RuntimeError("generated AppFlow catalog is missing number-row bindings")
            client.await_frame(after_frame=5)
            grid = witness.run_grid(corners_only)
            keyboard = witness.run_forwarded_row() if not corners_only else None
            report = {"resolution": [width, height], "grid": grid, "keyboardRow": keyboard,
                      "catalog": {"states": {n: witness.actions[f"SelectLookdevState{i}"]["id"] for i, n in enumerate(STATE_NAMES)},
                                  "angles": {n: witness.actions[f"SelectViewAngle{i}"]["id"] for i, n in enumerate(ANGLE_NAMES)},
                                  "keys": [{"key": k, "mods": list(m), "actionId": item["actionId"]} for (k, m), item in witness.chords.items() if k in {"Digit1", "Digit2", "Digit3", "Digit4"}]},
                      "rows": witness.rows}
            (out / "witness.json").write_text(json.dumps(report, indent=2) + "\n")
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
    parser = argparse.ArgumentParser(description=__doc__); parser.add_argument("--editor", required=True, type=Path); parser.add_argument("--document", required=True, type=Path); parser.add_argument("--out", required=True, type=Path); parser.add_argument("--descriptor", type=Path, help="shared descriptor path visible to the witness process"); parser.add_argument("--resolution", choices=("all", "1280x720", "1920x1080"), default="all"); parser.add_argument("--require-non-empty", action="store_true", help="fail the witness if a captured viewport has no drawn pixels")
    args = parser.parse_args()
    args.out.mkdir(parents=True, exist_ok=True)
    report = {}
    if args.resolution in ("all", "1280x720"):
        report["1280x720"] = run_session(args, 1280, 720, False)
    if args.resolution in ("all", "1920x1080"):
        report["1920x1080"] = run_session(args, 1920, 1080, True)
    (args.out / "report.json").write_text(json.dumps(report, indent=2) + "\n")
    checks = []
    for resolution, session in report.items():
        grid = session["grid"]
        checks += [grid["compileDelta"] == 0, grid["undoDepthBefore"] == grid["undoDepthAfter"], grid["repeatByteIdentical"], all(row["statusMatches"] for row in session["rows"])]
        if args.require_non_empty: checks.append(grid["nonEmptyViewport"])
        if resolution == "1280x720": checks.append(session["keyboardRow"] is not None and session["keyboardRow"]["allStatusMatches"])
    print(json.dumps(report, indent=2))
    return 0 if all(checks) else 1
if __name__ == "__main__":
    raise SystemExit(main())
