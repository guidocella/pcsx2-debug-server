"""Minimal Python client for the DebugServer, for scripts that need many calls
(sweeping a value and screenshotting each, say) without going through MCP.

    import sys; sys.path.insert(0, "/home/guido/.local/src/PCSX2-MCP/scripts")
    from pcsx2dbg import Debugger
    d = Debugger()
    d.load_state(1)            # pauses first, so it stays paused
    d.write_f32(0xfdd1c, 1.2)
    d.frame_advance(2)
    img = d.screenshot()       # PIL image (needs python-pillow), or d.screenshot_png()

Every DebugServer command (see the README's protocol table) is d.call("cmd", **params).
"""
import base64
import io
import json
import os
import socket
import struct


class DebugError(Exception):
    pass


class Debugger:
    def __init__(self, host="127.0.0.1", port=None):
        port = port or int(os.environ.get("PCSX2_DEBUG_PORT", 21512))
        self.sock = socket.create_connection((host, port))
        self.file = self.sock.makefile("rb")
        self.next_id = 1

    def call(self, cmd, **params):
        req = {"cmd": cmd, "id": self.next_id, **params}
        self.next_id += 1
        self.sock.sendall(json.dumps(req).encode() + b"\n")
        resp = json.loads(self.file.readline())
        if not resp.get("ok"):
            raise DebugError(f"{cmd}: {resp.get('error')}")
        return resp

    def status(self):
        return self.call("status")

    def pause(self):
        return self.call("pause")

    def resume(self):
        return self.call("resume")

    def load_state(self, slot_or_path, paused=True):
        """Load a slot (int) or path. A load keeps the VM running or paused as
        it was, so with paused=True it pauses first: the state then starts
        exactly where it was saved. The GS has no frame to screenshot until
        about 3 frames have been advanced."""
        if paused:
            self.pause()
        key = "slot" if isinstance(slot_or_path, int) else "path"
        self.call("load_state", **{key: slot_or_path})

    def save_state(self, slot_or_path):
        key = "slot" if isinstance(slot_or_path, int) else "path"
        return self.call("save_state", **{key: slot_or_path})

    def frame_advance(self, frames=1, timeout_ms=60000):
        return self.call("frame_advance", frames=frames, timeout_ms=timeout_ms)

    def read(self, address, length):
        return bytes.fromhex(self.call("read_memory", address=address, length=length)["hex"])

    def write(self, address, data):
        return self.call("write_memory", address=address, data=data.hex())

    def read_fmt(self, address, fmt):
        return struct.unpack("<" + fmt, self.read(address, struct.calcsize("<" + fmt)))

    def write_fmt(self, address, fmt, *values):
        return self.write(address, struct.pack("<" + fmt, *values))

    def read_u32(self, address):
        return self.read_fmt(address, "I")[0]

    def write_u32(self, address, value):
        self.write_fmt(address, "I", value)

    def read_f32(self, address):
        return self.read_fmt(address, "f")[0]

    def write_f32(self, address, value):
        self.write_fmt(address, "f", value)

    def press(self, inputs, frames=4, port=1):
        """Hold inputs for frames; from a pause this frame-advances and stays paused."""
        return self.call("pad_press", inputs=inputs, frames=frames, port=port)

    def screenshot_png(self, width=0, height=0, advance=True):
        """PNG bytes; 0x0 is the full internal resolution. Right after a
        load_state the GS has no frame yet: when paused and advance is set,
        frames are advanced one at a time until it has one."""
        for _ in range(10):
            try:
                return base64.b64decode(self.call("screenshot", width=width, height=height)["png_base64"])
            except DebugError as e:
                if not advance or "no frame" not in str(e):
                    raise
                self.frame_advance(1)
        raise DebugError("screenshot: still no frame after 10 frames")

    def screenshot(self, width=0, height=0, advance=True):
        from PIL import Image
        return Image.open(io.BytesIO(self.screenshot_png(width, height, advance))).convert("RGB")

    def reload_cheats(self):
        return self.call("reload_cheats")
