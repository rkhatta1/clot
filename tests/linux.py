#!/usr/bin/env python3
"""End-to-end takes on Linux without a dialog: a generated PipeWire picture goes
through the real MCP server, compositor and encoder, and the MP4 is probed."""
import json, os, subprocess, sys, tempfile, time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CLOT = os.environ.get("CLOT", f"{ROOT}/dist/clot")


def source(name, width=1280, height=800):
    p = subprocess.Popen(["gst-launch-1.0", "-q", "videotestsrc", "is-live=true", "pattern=smpte", "!",
                          f"video/x-raw,format=BGRx,width={width},height={height},framerate=60/1", "!",
                          "pipewiresink", "mode=provide", f"stream-properties=props,node.name={name},media.class=Video/Source"],
                         stderr=subprocess.DEVNULL)
    for _ in range(50):
        time.sleep(.1)
        for o in json.loads(subprocess.run(["pw-dump"], capture_output=True, text=True).stdout or "[]"):
            if o.get("info") and (o["info"].get("props") or {}).get("node.name") == name:
                return p, o["id"]
    p.kill()
    sys.exit("test source did not appear")


class Server:
    def __init__(self, node, folder, **env):
        self.p = subprocess.Popen([CLOT, "mcp", "--output-dir", folder], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                  text=True, env={**os.environ, "CLOT_TEST_NODE": str(node), **env})
        self.n = 0

    def raw(self, method, params):
        self.n += 1
        self.p.stdin.write(json.dumps({"jsonrpc": "2.0", "id": self.n, "method": method, "params": params}) + "\n")
        self.p.stdin.flush()
        r = json.loads(self.p.stdout.readline())
        assert r["id"] == self.n, r
        return r["result"]

    def __call__(self, tool, **args):
        return self.raw("tools/call", {"name": tool, "arguments": args})["structuredContent"]

    def close(self):
        self.p.stdin.close()
        assert self.p.wait(10) == 0


def probe(path):
    out = subprocess.run(["ffprobe", "-v", "error", "-count_packets", "-show_streams", "-of", "json", path], capture_output=True, text=True, check=True)
    return {s["codec_type"]: s for s in json.loads(out.stdout)["streams"]}


def take(node, folder, name, env={}, cues=True, seconds=2.5, **args):
    s = Server(node, folder, **env)
    assert s.raw("initialize", {"protocolVersion": "2025-11-25"})["serverInfo"]["name"] == "clot"
    assert s("list_windows")["windows"] == []
    assert "error" in s("start_recording", window_id=node), "a take needs a local choice first"
    assert s("list_windows", pick=True)["windows"][0]["window_id"] == node
    r = s("start_recording", window_id=node, out=name, **args)
    assert "error" not in r, r
    t = time.time()
    if cues:
        time.sleep(.5)
        s("move_cursor", x=.3, y=.4)
        time.sleep(.4)
        assert s("click_cue", x=.75, y=.6)["clicks"] == 1
    time.sleep(max(0, seconds - (time.time() - t)))
    r = s("stop_recording")
    assert "error" not in r, r
    assert s("stop_recording") == r, "stop is safe to retry"
    assert "error" in s("start_recording", window_id=node), "one choice is one take"
    s.close()
    v = probe(r["path"])
    assert int(v["video"]["nb_read_packets"]) == r["frames"], (v["video"], r)
    assert (v["video"]["width"], v["video"]["height"]) == (r["width"], r["height"])
    assert abs(r["duration_s"] - seconds) < .4, r
    assert not [f for f in os.listdir(folder) if f.startswith(".clot")]
    return r, v


if __name__ == "__main__":
    folder = sys.argv[1] if len(sys.argv) > 1 else tempfile.mkdtemp()
    p, node = source(f"clot-test-{os.getpid()}")
    try:
        cases = {
            "default": {},
            "hevc-30": dict(codec="hevc", fps=30, theme="macos"),
            "sound": dict(audio="system", theme="minimal", blur=[{"x": 0, "y": 0, "w": .4, "h": .5}]),
            "nvenc": dict(env={"CLOT_ENCODER": "nvenc"}),
            "cpu": dict(env={"CLOT_ENCODER": "libx264"}, fps=30),
        }
        for name, args in cases.items():
            if sys.argv[2:] and name not in sys.argv[2:]:
                continue
            r, v = take(node, folder, f"{name}.mp4", **args)
            if args.get("audio"):
                assert v["audio"]["codec_name"] == "aac" and abs(float(v["audio"]["duration"]) - r["duration_s"]) < .1, v
            print(f"ok {name:9}", {k: r[k] for k in ("encoder", "transfer", "frames", "late_by_frame", "worst_late_ms", "capture_fps", "mean_encode_ms", "max_encode_ms", "bytes")}, flush=True)
    finally:
        p.kill()
