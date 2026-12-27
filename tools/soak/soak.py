#!/usr/bin/env python3
"""Gig soak for DeckHand: samples a running app for hours and says whether the output stayed clean.

    python3 tools/soak/soak.py run --minutes 120 --out DIR --token-file FILE --playlist 3 --drive --record --overlay
    python3 tools/soak/soak.py report DIR

Without --drive and --record nothing in the app is changed: only GET requests and `ps`. Standard library only; macOS and
Linux. See docs/hardware/SOAK.md for the procedure and what the verdict does and does not prove.
"""
import argparse
import csv
import json
import os
import random
import signal
import subprocess
import sys
import time
import urllib.error
import urllib.request
from pathlib import Path

FIELDS = ["t", "clock", "ok", "xruns", "late", "callbacks", "cb_max_us", "cb_mean_us", "period_us", "engine_uptime_s",
          "engine_rss_mb", "ui_rss_mb", "engine_cpu", "ui_cpu", "engine_fds", "ui_fds", "playing", "automix", "queue",
          "rec_seconds", "rec_dropped", "overlay_ok", "note"]
MAX_SLOPE_MB_H = 5.0      # "memory flat"
MIN_JUDGE_MIN = 60        # shorter runs cannot judge a slope
STOP = False


class Api:
    def __init__(self, url, token):
        self.url, self.token = url.rstrip("/"), token

    def call(self, method, path, body=None):
        data = None if body is None else json.dumps(body).encode()
        req = urllib.request.Request(self.url + path, data=data, method=method)
        req.add_header("Authorization", "Bearer " + self.token)
        if data is not None:
            req.add_header("Content-Type", "application/json")
        with urllib.request.urlopen(req, timeout=5) as r:
            raw = r.read()
        return json.loads(raw) if raw else {}

    def get(self, path):
        return self.call("GET", path)

    def post(self, path, body=None):
        return self.call("POST", path, {} if body is None else body)


def sh(*args):
    try:
        return subprocess.run(args, capture_output=True, text=True, timeout=15).stdout
    except (OSError, subprocess.TimeoutExpired):
        return ""


def find_pids(port):
    """UI = the process listening on the API port; engine = its deckhand-engine child (or one it re-attached to)."""
    ui = next((int(x) for x in sh("lsof", "-nP", "-t", f"-iTCP:{port}", "-sTCP:LISTEN").split()), None)
    engines = []
    for line in sh("ps", "-Ao", "pid=,ppid=,comm=").splitlines():
        parts = line.split(None, 2)
        if len(parts) == 3 and os.path.basename(parts[2]).startswith("deckhand-engine"):
            engines.append((int(parts[0]), int(parts[1])))
    child = next((p for p, pp in engines if pp == ui), None)
    return ui, child or (engines[0][0] if len(engines) == 1 else None)


def proc(pid):
    if not pid:
        return None, None, None
    out = sh("ps", "-o", "rss=,%cpu=", "-p", str(pid)).split()
    if len(out) < 2:
        return None, None, None
    fds = max(0, len(sh("lsof", "-nP", "-p", str(pid)).splitlines()) - 1)
    return round(int(out[0]) / 1024, 1), float(out[1].replace(",", ".")), fds


# ---- driving: what a set does to the mixer, through the public API --------------------------------------------------

class Driver:
    """Automix plays the queue; every 20 to 60 s one effect, filter or sampler move is made and undone later."""

    def __init__(self, api, playlist, seed):
        self.api, self.playlist, self.rng = api, playlist, random.Random(seed)
        self.next_at, self.undo, self.actions, self.refused = 0.0, [], 0, 0

    def fill(self):
        self.api.post("/v1/queue/add", {"playlist": self.playlist, "force": True})

    def start(self):
        self.fill()
        self.api.post("/v1/automix/start")

    def control(self, name, value):
        scope, rest = name.split(".", 1)
        path = {"mixer": f"/v1/mixer/{rest}"}.get(scope) or (
            f"/v1/decks/{scope[4:]}/{rest}" if scope.startswith("deck") else "/v1/sampler/" + rest.replace(".", "/", 1))
        try:
            self.api.post(path, {"value": value})
            self.actions += 1
        except urllib.error.HTTPError:
            self.refused += 1

    def tick(self, t, queue_size, automix):
        for due, name, value in [u for u in self.undo if u[0] <= t]:
            self.control(name, value)
        self.undo = [u for u in self.undo if u[0] > t]
        if queue_size is not None and queue_size < 2:
            self.fill()
        if automix == "stopped":
            self.api.post("/v1/automix/start")
        if t < self.next_at:
            return ""
        self.next_at = t + self.rng.uniform(20, 60)
        deck = self.rng.choice([1, 2])
        kind = self.rng.choice(["fx", "fx", "filter", "colour", "loop", "sampler"])
        if kind == "fx":
            self.control("mixer.fx1.select", self.rng.randrange(0, 8))
            self.control("mixer.fx1.wet", round(self.rng.uniform(0.2, 0.7), 2))
            self.control("mixer.fx1.on", 1)
            self.undo.append((t + 8, "mixer.fx1.on", 0))
        elif kind in ("filter", "colour"):
            if kind == "colour":
                self.control(f"deck{deck}.color_fx", self.rng.randrange(0, 6))
            self.control(f"deck{deck}.filter", round(self.rng.uniform(0.25, 0.75), 2))
            self.undo += [(t + 10, f"deck{deck}.filter", 0.5), (t + 10, f"deck{deck}.color_fx", 0)]
        elif kind == "loop":
            self.control(f"deck{deck}.key_lock", 1)
            self.undo.append((t + 15, f"deck{deck}.key_lock", 0))
        else:
            self.control(f"sampler.{self.rng.randrange(1, 5)}.trigger", 1)
        return kind

    def restore(self):
        for _, name, value in self.undo:
            self.control(name, value)
        self.undo = []


# ---- run -------------------------------------------------------------------------------------------------------------

def run(a):
    out = Path(a.out)
    if (out / "samples.csv").exists():
        sys.exit(f"error: {out} already holds a run; choose a new folder")
    token = Path(a.token_file).expanduser().read_text().strip()
    api = Api(a.url, token)
    status = api.get("/v1/status")
    health = api.get("/v1/engine/health")
    if a.drive and not a.playlist:
        sys.exit("error: --drive needs --playlist ID")
    out.mkdir(parents=True, exist_ok=True)
    port = a.url.rstrip("/").rsplit(":", 1)[-1]
    ui, eng = find_pids(port)
    meta = {"started": time.strftime("%Y-%m-%d %H:%M:%S"), "minutes": a.minutes, "interval": a.interval,
            "device": status.get("audio_device"), "sample_rate": health["sample_rate"],
            "buffer_frames": health["buffer_frames"], "drive": a.drive, "record": a.record, "overlay": a.overlay,
            "seed": a.seed, "separate_engine": eng is not None, "os": sh("uname", "-srm").strip()}
    driver = Driver(api, a.playlist, a.seed) if a.drive else None
    if driver:
        driver.start()
    rec_started = None
    if a.record:
        meta["recording"] = api.post("/v1/recording/start").get("path")
        rec_started = time.monotonic()
    (out / "meta.json").write_text(json.dumps(meta, indent=2))

    def on_signal(*_):
        global STOP
        STOP = True
    signal.signal(signal.SIGINT, on_signal)
    signal.signal(signal.SIGTERM, on_signal)

    t0 = time.monotonic()
    print(f"soak: {a.minutes:g} min on {meta['device']!r}, every {a.interval:g} s, to {out} (Ctrl-C ends early)", flush=True)
    last_print = -1e9
    with open(out / "samples.csv", "w", newline="") as f:
        w = csv.DictWriter(f, FIELDS)
        w.writeheader()
        n = 0
        while not STOP and time.monotonic() - t0 < a.minutes * 60:
            t = time.monotonic() - t0
            row = {"t": round(t, 1), "clock": time.strftime("%H:%M:%S"), "ok": 1, "note": ""}
            try:
                h = api.get("/v1/engine/health")
                row.update(xruns=h["xruns"], late=h["late_callbacks"], callbacks=h["callbacks"],
                           cb_max_us=round(h["callback_max_us"]), cb_mean_us=round(h["callback_mean_us"], 1),
                           period_us=round(h["period_us"]), engine_uptime_s=round(h["uptime_s"], 1))
                decks = api.get("/v1/decks")
                decks = decks if isinstance(decks, list) else decks.get("decks", [])
                row["playing"] = sum(1 for d in decks if d.get("playing"))
                row["automix"] = api.get("/v1/automix").get("state")
                row["queue"] = len(api.get("/v1/queue")["upcoming"])
                r = api.get("/v1/recording")
                row.update(rec_seconds=round(r["seconds"], 1), rec_dropped=r["dropped_frames"])
                if driver:
                    row["note"] = driver.tick(t, row["queue"], row["automix"])
            except (OSError, ValueError, KeyError) as e:
                row["ok"], row["note"] = 0, f"{type(e).__name__}: {e}"[:120]
                ui, eng = find_pids(port)  # a restarted process has a new pid
            if a.overlay:
                try:
                    with urllib.request.urlopen(a.overlay_url + "/now-playing.json", timeout=3) as r:
                        json.loads(r.read())
                    row["overlay_ok"] = 1
                except (OSError, ValueError):
                    row["overlay_ok"] = 0
            row["engine_rss_mb"], row["engine_cpu"], row["engine_fds"] = proc(eng)
            row["ui_rss_mb"], row["ui_cpu"], row["ui_fds"] = proc(ui)
            if row["ui_rss_mb"] is None or (meta["separate_engine"] and row["engine_rss_mb"] is None):
                ui, eng = find_pids(port)
            w.writerow(row)
            f.flush()
            if t - last_print >= 60 or not row["ok"]:
                last_print = t
                print(f"{row['clock']} {t / 60:6.1f} min  xruns {row.get('xruns')}  late {row.get('late')}  engine "
                      f"{row['engine_rss_mb']} MB  ui {row['ui_rss_mb']} MB  playing {row.get('playing')}  {row['note']}",
                      flush=True)
            n += 1
            while not STOP and time.monotonic() < t0 + n * a.interval:
                time.sleep(min(0.25, max(0.0, t0 + n * a.interval - time.monotonic())))
    if a.record:
        try:
            meta["recording"] = api.post("/v1/recording/stop").get("path") or meta["recording"]
            meta["record_wall_s"] = round(time.monotonic() - rec_started, 1)
        except OSError as e:
            print(f"warning: could not stop the recording: {e}")
    if driver:
        try:
            driver.restore()
            api.post("/v1/automix/stop")
        except OSError:
            pass
        meta.update(actions=driver.actions, actions_refused=driver.refused)
    meta["ended"] = time.strftime("%Y-%m-%d %H:%M:%S")
    (out / "meta.json").write_text(json.dumps(meta, indent=2))
    return report(out)


# ---- report ----------------------------------------------------------------------------------------------------------

def num(v):
    return float(v) if v not in ("", None) else None


def slope_mb_h(points, bucket_s=600, skip_s=1200):
    """Trend of the lowest value of each complete 10-minute window after the first 20 minutes. Minima, because resident
    memory goes up and down with the length of the loaded tracks; a leak lifts the floor. Incomplete windows are left
    out: their minimum is too high or too low by chance and would tilt the line."""
    if not points:
        return None
    end = points[-1][0]
    lows = {}
    for t, v in points:
        k = int(t // bucket_s)
        if t >= skip_s and (k + 1) * bucket_s <= end + 60:
            lows[k] = min(v, lows.get(k, v))
    p = [(k * bucket_s, v) for k, v in lows.items()]
    if len(p) < 3:
        return None
    mt, mv = sum(x for x, _ in p) / len(p), sum(y for _, y in p) / len(p)
    return 3600 * sum((x - mt) * (y - mv) for x, y in p) / sum((x - mt) ** 2 for x, _ in p)


def check_wav(path, buffer_frames=256, step=64):
    """Looks for holes in a PCM WAV, in steps of 64 frames so that one lost audio buffer is found wherever it falls:
    digital zero for at least two steps but under half a second, with sound on both sides; and audio equal, byte for
    byte, to what came one audio buffer earlier. Clicks and other discontinuities are not detected."""
    with open(path, "rb") as f:
        if f.read(4) not in (b"RIFF", b"RF64"):
            return {"error": "not a WAV file"}
        f.seek(12)
        fmt = None
        while True:
            head = f.read(8)
            if len(head) < 8:
                return {"error": "no data chunk"}
            size = int.from_bytes(head[4:], "little")
            if head[:4] == b"fmt ":
                fmt = f.read(size + (size & 1))
            elif head[:4] == b"data":
                break
            else:
                f.seek(size + (size & 1), 1)
        rate, align = int.from_bytes(fmt[4:8], "little"), int.from_bytes(fmt[12:14], "little")
        n, lag = step * align, max(1, buffer_frames // step)
        zero, past = bytes(n), [b""] * lag
        holes, repeats, silence = [], [], 0
        i = run_len = same = 0
        sounded = False
        while len(b := f.read(n)) == n:
            if b == zero:
                run_len += 1
                same = 0
            else:
                if sounded and run_len >= 2:
                    ms = run_len * step * 1000 / rate
                    if ms < 500:
                        holes.append((round((i - run_len) * step / rate, 2), round(ms, 1)))
                    else:
                        silence += ms
                run_len, sounded = 0, True
                same = same + 1 if b == past[i % lag] else 0
                if same == 2:
                    repeats.append(round(i * step / rate, 2))
            past[i % lag] = b
            i += 1
    return {"seconds": round(i * step / rate, 1), "rate": rate, "holes": holes, "repeats": repeats,
            "long_silence_s": round(silence / 1000, 1)}


def chart(rows, path):
    W, H, L, R = 900, 150, 60, 15
    tmax = max(r["t"] for r in rows) or 1
    specs = [("Engine memory (MB)", "engine_rss_mb"), ("App memory (MB)", "ui_rss_mb"),
             ("Mean callback (µs)", "cb_mean_us"), ("Dropouts (xruns, total)", "xruns")]
    s = [f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {W} {H * len(specs)}" font-family="sans-serif" font-size="12">',
         '<rect width="100%" height="100%" fill="#fff"/>']
    for k, (title, key) in enumerate(specs):
        pts = [(r["t"], r[key]) for r in rows if r[key] is not None]
        y0 = k * H
        s.append(f'<text x="{L}" y="{y0 + 16}" font-weight="bold">{title}</text>')
        if not pts:
            continue
        hi = max(v for _, v in pts) * 1.1 or 1
        top, bot = y0 + 26, y0 + H - 22
        s.append(f'<path d="M{L} {top}V{bot}H{W - R}" stroke="#999" fill="none"/>')
        s.append(f'<text x="{L - 6}" y="{top + 4}" text-anchor="end">{hi:.0f}</text><text x="{L - 6}" y="{bot}" text-anchor="end">0</text>')
        s.append(f'<text x="{W - R}" y="{bot + 14}" text-anchor="end">{tmax / 60:.0f} min</text>')
        d = " ".join(f"{L + (W - L - R) * t / tmax:.1f},{bot - (bot - top) * v / hi:.1f}" for t, v in pts)
        s.append(f'<polyline points="{d}" fill="none" stroke="#14405E" stroke-width="1.5"/>')
    path.write_text("\n".join(s + ["</svg>"]), encoding="utf-8")


def report(out):
    out = Path(out)
    meta = json.loads((out / "meta.json").read_text())
    with open(out / "samples.csv", newline="") as f:
        raw = list(csv.DictReader(f))
    rows = [{k: (v if k in ("clock", "automix", "note") else num(v)) for k, v in r.items()} for r in raw]
    good = [r for r in rows if r["ok"]]
    if len(good) < 2:
        print("not enough samples")
        return 2
    minutes = rows[-1]["t"] / 60

    def grown(key):  # counters restart from 0 with a new engine process
        total, prev = 0.0, good[0][key]
        for r in good[1:]:
            total += r[key] - prev if r[key] >= prev else r[key]
            prev = r[key]
        return int(total)

    xr, late = grown("xruns"), grown("late")
    restarts = sum(1 for p, r in zip(good, good[1:]) if r["engine_uptime_s"] < p["engine_uptime_s"])
    slopes = {n: slope_mb_h([(r["t"], r[k]) for r in good if r[k] is not None])
              for n, k in (("engine", "engine_rss_mb"), ("app", "ui_rss_mb"))}
    null_dev = "null" in (meta.get("device") or "").lower()
    checks = []  # (name, PASS | FAIL | NOT JUDGED, detail)

    def add(name, ok, detail):
        checks.append((name, "NOT JUDGED" if ok is None else "PASS" if ok else "FAIL", detail))

    add("Length", minutes >= 119 or None, f"{minutes:.1f} min (the gate asks for 120)")
    add("Dropouts (xruns)", None if null_dev else xr == 0, f"{xr}" + (" (the null device cannot show dropouts)" if null_dev else ""))
    add("Late callbacks", None if null_dev else late == 0,
        f"{late}; longest callback {max(r['cb_max_us'] for r in good):.0f} of {good[-1]['period_us']:.0f} µs"
        + (" (the null device has no realtime thread, so a busy machine delays it)" if null_dev else ""))
    add("Engine kept running", restarts == 0, f"{restarts} restarts")
    add("API answered", len(good) == len(rows), f"{len(rows) - len(good)} of {len(rows)} samples failed")
    for name, s in slopes.items():
        ok = None if s is None or minutes < MIN_JUDGE_MIN else s < MAX_SLOPE_MB_H
        add(f"Memory flat, {name}", ok, "run too short" if s is None else f"{s:+.1f} MB/h (limit {MAX_SLOPE_MB_H:g})")
    if meta["drive"]:
        quiet = sum(1 for r in good[2:] if not r["playing"])
        add("Always a deck playing", quiet == 0, f"{quiet} samples with nothing playing; {meta.get('actions', 0)} control moves, {meta.get('actions_refused', 0)} refused")
    if meta["overlay"]:
        bad = sum(1 for r in rows if r["overlay_ok"] == 0)
        add("Overlay answered", bad == 0, f"{bad} of {len(rows)} requests failed")
    if meta["record"]:
        dropped = max((r["rec_dropped"] or 0) for r in good)
        add("Recorder kept up", dropped == 0, f"{dropped:.0f} frames dropped")
        p = meta.get("recording")
        if p and os.path.exists(p) and meta.get("record_wall_s"):
            wav = check_wav(p, meta["buffer_frames"])
            if "error" in wav:
                add("Recording readable", False, wav["error"])
            else:
                diff = wav["seconds"] - meta["record_wall_s"]
                add("Recording length", abs(diff) < 2, f"{wav['seconds']} s, {diff:+.1f} s against the clock")
                add("Recording has no holes", not wav["holes"] and not wav["repeats"],
                    f"{len(wav['holes'])} short gaps, {len(wav['repeats'])} repeated blocks, {wav['long_silence_s']:g} s of longer silence"
                    + "".join(f"; gap at {t} s ({ms} ms)" for t, ms in wav["holes"][:5]))
        else:
            add("Recording checked", None, "file not found or not stopped cleanly")
    verdict = "FAIL" if any(c[1] == "FAIL" for c in checks) else "INCOMPLETE" if any(c[1] == "NOT JUDGED" for c in checks) else "PASS"
    chart(good, out / "chart.svg")
    md = [f"# Soak result: {verdict}", "", f"{meta['started']} to {meta.get('ended', '?')} · output {meta['device']} · "
          f"{meta['sample_rate']} Hz, {meta['buffer_frames']} frames · {meta['os']}", "", "| Check | Result | Detail |", "|---|---|---|"]
    md += [f"| {n} | {r} | {d} |" for n, r, d in checks]
    peak = {k: max((r[k] or 0) for r in good) for k in ("engine_rss_mb", "ui_rss_mb", "engine_fds", "ui_fds", "engine_cpu", "ui_cpu")}
    md += ["", f"Peaks: engine {peak['engine_rss_mb']:.0f} MB, {peak['engine_cpu']:.0f} % CPU, {peak['engine_fds']:.0f} open files; "
           f"app {peak['ui_rss_mb']:.0f} MB, {peak['ui_cpu']:.0f} % CPU, {peak['ui_fds']:.0f} open files.", "", "![chart](chart.svg)", ""]
    (out / "summary.md").write_text("\n".join(md), encoding="utf-8")
    print("\n".join(md[:-2]))
    return {"PASS": 0, "FAIL": 1, "INCOMPLETE": 3}[verdict]


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    r = sub.add_parser("run")
    r.add_argument("--minutes", type=float, default=120)
    r.add_argument("--interval", type=float, default=10)
    r.add_argument("--out", required=True, help="new folder for samples, summary and chart")
    r.add_argument("--url", default="http://127.0.0.1:7373")
    r.add_argument("--token-file", default="~/Library/Application Support/DeckHand/api-admin-token.txt")
    r.add_argument("--playlist", type=int, help="playlist the driver plays")
    r.add_argument("--drive", action="store_true", help="play the playlist with automix and move effects (changes the app's state)")
    r.add_argument("--record", action="store_true", help="record the master output and check the file afterwards")
    r.add_argument("--overlay", action="store_true", help="also poll the now-playing overlay server")
    r.add_argument("--overlay-url", default="http://127.0.0.1:8765")
    r.add_argument("--seed", type=int, default=1)
    p = sub.add_parser("report")
    p.add_argument("dir")
    a = ap.parse_args()
    try:
        sys.exit(run(a) if a.cmd == "run" else report(a.dir))
    except urllib.error.HTTPError as e:
        sys.exit(f"error: {e.url}: HTTP {e.code} {e.read()[:200].decode(errors='replace')}")
    except OSError as e:
        sys.exit(f"error: {e} (is DeckHand running with its API on?)")


if __name__ == "__main__":
    main()
