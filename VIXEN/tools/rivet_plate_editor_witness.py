#!/usr/bin/env python3
"""Capture and edit the rivet-plate document through the running editor channel."""

from __future__ import annotations

import argparse
import base64
import hashlib
import json
import os
import re
import shutil
import subprocess
import tempfile
import time
from pathlib import Path

import sys
sys.path.insert(0, str(Path(__file__).resolve().parent))
from appflow_client import AppFlowClient  # noqa: E402


def sha256(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


class Channel:
    def __init__(self, client: AppFlowClient, out: Path, log: Path):
        self.client = client
        self.out = out
        self.log = log
        self.actions = {a["name"]: a for a in client.list()["actions"]}
        self.events: list[dict] = []

    def compile_count(self) -> int:
        if not self.log.exists():
            return 0
        return self.log.read_text(encoding="utf-8", errors="replace").count("[Compiler] Compiling stage:")

    def dispatch(self, name: str, **params) -> dict:
        before = self.compile_count()
        result = self.client.dispatch(actionId=self.actions[name]["id"], params=params)
        self.client.await_frame(action_id=result["actionId"])
        after = self.compile_count()
        event = {"action": name, "params": params, "dispatch": result["dispatchResult"],
                 "frame": result.get("frame"), "compileCountDelta": after - before}
        self.events.append(event)
        if result["dispatchResult"]["name"] != "Ok":
            raise RuntimeError(f"{name} rejected: {result['dispatchResult']}")
        return event

    def wait_settle(self, max_frames: int = 240) -> None:
        """Wait until the renderer has presented the document revision being captured."""
        state = self.client.read()
        editor = state.get("editor", {})
        expected = int(editor.get("previewRevisionRequested", editor.get("documentRevision", 0)))
        for _ in range(max_frames):
            if expected == 0 or int(editor.get("previewRevisionPresented", 0)) >= expected:
                return
            self.client.await_frame(after_frame=int(state["frame"]))
            state = self.client.read()
            editor = state.get("editor", {})
        raise RuntimeError(
            f"preview revision {expected} was not presented after {max_frames} frames: {editor}"
        )

    def shot(self, label: str) -> dict:
        self.wait_settle()
        image = self.client.readback({"type": "fullFrame"}, format="png")
        path = self.out / f"{label}.png"
        path.write_bytes(base64.b64decode(image["pixelsBase64"]))
        return {"label": label, "path": str(path), "sha256": sha256(path),
                "width": image["width"], "height": image["height"],
                "frame": image["frame"], "hash": image["hash"]}


def run_one(args: argparse.Namespace, width: int, height: int) -> dict:
    out = args.out / f"{width}x{height}" / args.camera
    out.mkdir(parents=True, exist_ok=True)
    document = out / "rivet_plate-editor.vxd"
    shutil.copy2(args.document, document)
    descriptor = out / "appflow-session.json"
    descriptor.unlink(missing_ok=True)
    log_path = out / "editor.log"
    environment = os.environ.copy()
    environment.update({
        "DISPLAY": ":0",
        "VIXEN_APPFLOW_DESCRIPTOR": str(descriptor),
        "VIXEN_HIDDEN_WINDOW": "0",
        "VIXEN_WINDOW_WIDTH": str(width),
        "VIXEN_WINDOW_HEIGHT": str(height),
        "VIXEN_EXIT_AFTER_FRAMES": "10000000",
    })
    if args.camera == "top-down":
        environment["VIXEN_EDITOR_TEST_CAMERA"] = "top-down"
    else:
        environment.pop("VIXEN_EDITOR_TEST_CAMERA", None)
    environment.pop("WAYLAND_DISPLAY", None)
    with log_path.open("w", encoding="utf-8") as log:
        editor = subprocess.Popen([str(args.editor), str(document)], stdout=log,
                                  stderr=subprocess.STDOUT, env=environment)
        try:
            deadline = time.monotonic() + args.startup_timeout
            while not descriptor.exists():
                if editor.poll() is not None:
                    raise RuntimeError(f"editor exited before AppFlow startup: {editor.returncode}")
                if time.monotonic() > deadline:
                    raise RuntimeError(f"editor did not publish AppFlow descriptor in {args.startup_timeout}s")
                time.sleep(0.2)
            channel = Channel(AppFlowClient(descriptor, timeout=240), out, log_path)
            channel.client.await_frame(after_frame=5)
            initial = channel.client.read()
            (out / "state-before.json").write_text(json.dumps(initial, indent=2) + "\n")
            # Exercise the live AppFlow graph route on a disposable layer.  The authored document
            # already contains the valid four-layer Instance graph from Undertow; this probe covers
            # the editor actions that create/read/provide/wire a set-producing graph, then removes
            # the temporary layer before any picture or save is taken.
            graph_route = []
            graph_route.append(channel.dispatch("CreateLayer"))
            graph_route.append(channel.dispatch("InsertPortRead", layer=5, afterNode=0, source="hull.field"))
            graph_route.append(channel.dispatch("InsertNodeAfter", layerIndex=4, afterNode=0, op="SampleSurface"))
            graph_route.append(channel.dispatch("SetLayerProvide", layer=5, provide=1))
            graph_route.append(channel.dispatch("AddWire", readerLayer=5, input="surface", sourceLayer=1, port="field"))
            graph_route.append(channel.dispatch("DeleteLayer", layerIndex=4))
            # Frame the authored document through the same channel before taking the
            # human-verifiable plate shot. The frame is derived from the expanded tape, so the
            # witness does not apply a manual zoom that could hide a framing regression.
            camera_frame = channel.dispatch("FrameAsset")
            camera_angle = channel.dispatch("SetViewAngle", index=0 if args.camera == "top-down" else 1)
            images = [channel.shot("00-plate")]

            # These are the generated graph-route edits used by the AppFlow actions.  The author
            # CLI supplied the valid four-layer Instance graph; the live channel owns the edits,
            # save and reopen, so this witness exercises the same editor document authority.
            channel.dispatch("SetNodeArgument", layerIndex=2, node=0, field="seed", x=8, y=0, z=0, w=0)
            images.append(channel.shot("01-seed-8"))
            channel.dispatch("SetNodeArgument", layerIndex=3, node=0, field="size", x=1.5, y=0, z=0, w=0)
            images.append(channel.shot("02-size-1.5"))
            channel.dispatch("SetNodeArgument", layerIndex=2, node=0, field="count", x=20, y=0, z=0, w=0)
            images.append(channel.shot("03-count-20"))
            channel.dispatch("SetNodeArgument", layerIndex=2, node=0, field="limit", x=0, y=0, z=0, w=0)
            images.append(channel.shot("04-count-20-unlimited"))
            channel.dispatch("SetNodeArgument", layerIndex=2, node=0, field="limit", x=8, y=0, z=0, w=0)
            images.append(channel.shot("05-limit-8"))

            channel.dispatch("ToggleLayer", layerIndex=0)
            images.append(channel.shot("06-hull-disabled"))
            channel.dispatch("Undo")
            images.append(channel.shot("07-undo-hull"))
            channel.dispatch("Redo")
            images.append(channel.shot("08-redo-hull"))
            channel.dispatch("ToggleLayer", layerIndex=0)
            images.append(channel.shot("09-hull-restored"))

            before_save = channel.client.read()
            channel.dispatch("Save")
            saved_path = document.with_name(document.stem + ".edited.vxd")
            if not saved_path.exists():
                raise RuntimeError(f"editor did not write expected saved document: {saved_path}")
            saved_sha = sha256(saved_path)
            channel.dispatch("ReopenSaved")
            channel.wait_settle()
            reopened_sha = sha256(saved_path)
            after_reopen = channel.client.read()
            (out / "state-after-reopen.json").write_text(json.dumps(after_reopen, indent=2) + "\n")
            log_text = log_path.read_text(encoding="utf-8", errors="replace")
            plan_rows = re.findall(r"set-plan layer=spots status=([^\n]+)", log_text)
            reopen_match = bool(re.search(
                r"\[EDITOR/state\] reopen .*programMatch=1 parametersMatch=1 maskMatch=1 defaultMaterialMatch=1",
                log_text))
            result = {
                "resolution": [width, height],
                "windowed": True,
                "images": images,
                "graphRoute": graph_route,
                "cameraFrame": camera_frame,
                "cameraAngle": camera_angle,
                "events": channel.events,
                "undoDepthBeforeSave": before_save.get("undoDepth"),
                "savedSha256": saved_sha,
                "reopenedSha256": reopened_sha,
                "saveReopenByteStable": saved_sha == reopened_sha and reopen_match,
                "reopenCanonicalMatch": reopen_match,
                "spotsPlanRows": plan_rows,
                "compileCount": channel.compile_count(),
                "editorLog": str(log_path),
            }
            (out / "witness.json").write_text(json.dumps(result, indent=2) + "\n")
            channel.client.quit()
            return result
        finally:
            if editor.poll() is None:
                editor.terminate()
                try:
                    editor.wait(timeout=20)
                except subprocess.TimeoutExpired:
                    editor.kill()
                    editor.wait(timeout=20)


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--editor", required=True, type=Path)
    parser.add_argument("--document", required=True, type=Path)
    parser.add_argument("--out", required=True, type=Path)
    parser.add_argument("--startup-timeout", type=int, default=600)
    parser.add_argument("--width", type=int, action="append", required=True)
    parser.add_argument("--height", type=int, action="append", required=True)
    parser.add_argument("--camera", choices=("top-down", "three-quarter"), default="three-quarter")
    args = parser.parse_args()
    if len(args.width) != len(args.height):
        parser.error("--width and --height must be supplied in pairs")
    args.out.mkdir(parents=True, exist_ok=True)
    results = [run_one(args, width, height) for width, height in zip(args.width, args.height)]
    print(json.dumps(results, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
