"""common.py: what the other files share: folders, the schedule of a launch, and the way from Tracy's recording to numbers. Python's standard library only.
Two clocks: "real" is seconds since 1970, "trace" is seconds since the program's profiler started."""
import array, bisect, datetime, gzip, json, os, re, statistics, subprocess, threading

import presets
from presets import BASE, PATHS, PCS, PHASES, PRESETS

MATERIALS = 25              # textures of one copy that stream.spawn makes
TEXTURE_BYTES = 16 << 20    # 4096 x 4096, BC3, one mip
SETTLE = 0.3                # seconds after a step until the quiet time begins
CUT = 0.05                  # seconds at the start of a stream that don't count for the frame: the spawn itself holds the main thread up


def read(path, default=""):
	try:
		with open(path, errors="replace") as f:
			return f.read()
	except OSError:
		return default


def read_json(path, default=None):
	try:
		return json.loads(read(path) or "null") or default
	except ValueError:
		return default


def write_json(path, value, indent=1):
	with open(path + ".new", "w") as f:
		json.dump(value, f, indent=indent)
		f.flush()
		os.fsync(f.fileno())   # after a power cut the file is the old one or the new one, never empty
	os.replace(path + ".new", path)


def write_gz(path, value):
	with gzip.open(path, "wt", compresslevel=5) as f:
		json.dump(value, f, separators=(",", ":"))


def read_gz(path):
	with gzip.open(path, "rt") as f:
		return json.load(f)


def aliases():
	"""the engine's path aliases, from the fsgame.json that the program reads too"""
	bin_folder = os.path.join(REPO, "Snowflake", "bin")
	paths = {"BIN": os.path.join(bin_folder, "any-build")}
	for p in read_json(os.path.join(bin_folder, "fsgame.json"))["paths"]:
		paths[p["alias"]] = os.path.normpath(os.path.join(paths[p["root"]], p["path"]))
	return paths


REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
ALIAS = aliases()
TEXTURES = os.path.join(ALIAS["ASSET_DIR"], "StreamTest")       # the jsons, and the texture sets in sets/
SETS = os.path.join(TEXTURES, "sets")
HOME = os.path.join(ALIAS["USER_DATA"], "stream_bench")         # everything that the bench writes, git ignores it
RESULTS, RUN = (os.path.join(HOME, n) for n in ("results", "run"))
TRACY = [os.path.join(REPO, "Tools", n) for n in ("TracyCapture", "TracyCsvExport")]   # BuildTracy.sh makes them


def without_home(text):
	return text.replace(REPO, "<repository>").replace(os.path.expanduser("~"), "~")


def pct(values, p):
	v = sorted(values)
	return v[min(len(v) - 1, int(len(v) * p))] if v else None


def med(values):
	v = [x for x in values if x is not None]
	return statistics.median(v) if v else None


# ------------------------------------------------------------------------------------------------------- the settings of a launch

def settings_of(name, pc):
	"""every setting that the program gets for this preset"""
	p = PRESETS[name]
	return {**BASE, **PCS[pc]["settings"], **PATHS[p["path"]], **p["settings"]}


def schedule_of(name, pc, pass_no=1, streams=presets.STREAMS, slower=1):
	"""{"steps": [(seconds, console line)], "seconds": length, "streams": [{"spawn", "clear", "textures", "phase", "counted"}]}. slower: this many times as long until the textures are cleared"""
	p, copies = PRESETS[name], PCS[pc]["copies"]
	hold, gap, first = p.get("hold", presets.HOLD) * slower, p.get("gap", presets.GAP), presets.FIRST
	steps = [(presets.GAME_AT + 0.3, "stream.dropcache")]
	if p.get("game", True):
		steps.append((presets.GAME_AT, presets.GAME))
	else:   # with the game off, every frame gets exactly the same GPU work
		steps.append((first + 2.0, "burn.Freeze true"))
		first += 3.0
	order, kinds = PHASES[p["phases"]] if "phases" in p else ("fixed", [("", [])])
	each = max(1, -(-streams // len(kinds)))
	if order == "alternate" and pass_no % 2 == 0:
		kinds = kinds[::-1]
	row = [kind for _ in range(each) for kind in kinds] if order == "alternate" else [kind for kind in kinds for _ in range(each if len(kinds) == 1 else 1)]
	out, now = [], None
	for i, (phase, settings) in enumerate([row[0]] + row):   # the first one once more: it warms up
		t = first + i * (hold + gap)
		if phase != now:
			at = t - 1.0 if i == 0 else t - gap + 0.2
			steps += [(at + 0.01 * k, line) for k, line in enumerate(settings)]
			now = phase
		steps += [(t, f"stream.spawn 4k {copies}"), (t + hold, "stream.clear"), (t + hold + 0.1, "stream.dropcache")]
		out.append({"spawn": round(t, 3), "clear": round(t + hold, 3), "textures": copies * MATERIALS, "phase": phase, "counted": i > 0})
	steps = sorted((round(t, 3), line) for t, line in steps)
	return {"steps": steps, "seconds": steps[-1][0] + 1.0, "streams": out}


def steps_text(schedule):
	return ";".join(f"{t:g}:{line}" for t, line in schedule["steps"])


# -------------------------------------------------------------------------------------------------------------- reading a recording

FRAME_ZONES = {"Container load writes": "array", "Container gathers": "bar", "Sim tick": "update", "Acquire image": "acquire", "Present (vkQueuePresentKHR)": "present"}
WORK_ZONES = {"Texture chunk decode": "decode", "Host image copy": "host_copy", "Texture chunk copy": "memcpy", "Waiting for io_uring reads": "wait_reads", "Waiting for the read budget": "wait_budget",
	"Texture staging reserve": "wait_staging", "Waiting for a host copy slot": "wait_slot", "Paused by the frame scheduler": "workers_held", "Streaming line: paused by the frame scheduler": "submits_held"}
GPU_ZONES = {"GPU Burn": "burn", "Chunked Streaming Copies": "submits"}
TEXTURE_LINE = re.compile(r"Texture2 .*\b(LOAD requested|LOADED|LOAD FAILED|UNLOAD)\b")


def tool(name):
	"""tracy-capture or tracy-csvexport: the one in Tools, else an installed one"""
	places = TRACY + os.environ.get("PATH", "").split(":")
	return next((os.path.join(d, name) for d in places if os.path.isfile(os.path.join(d, name)) and os.access(os.path.join(d, name), os.X_OK)), None)


def export(trace, flag):
	p = subprocess.Popen([tool("tracy-csvexport"), flag, trace], stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, env=dict(os.environ, LC_ALL="C", TRACY_FRAMECOUNT_FIX="1"))
	limit = threading.Timer(300, p.kill)   # with a recording that was cut off it can run forever
	limit.start()
	try:
		yield from p.stdout
		p.wait()
	finally:
		limit.cancel()
		if p.poll() is None:
			p.kill()
		p.stdout.close()
		p.wait()
	if p.returncode:
		raise OSError(f"tracy-csvexport {flag} ended with {p.returncode}")


def read_messages(trace):
	"""[(trace seconds, what, texture's id, by host copy)]"""
	out = []
	for raw in export(trace, "-m"):
		if b"Texture2" in raw:
			text, _, t = raw.decode(errors="replace").rstrip("\n").rpartition(",")
			if (m := TEXTURE_LINE.search(text)) and t.isdigit():
				i = re.search(r"\bid=(\d+)", text)
				out.append((int(t) / 1e9, m.group(1), i.group(1) if i else None, "(host image copy)" in text))
	return sorted(out, key=lambda x: x[0])


def read_zones(trace):
	"""our name of a zone -> two arrays (start, length) in ns, sorted by start"""
	want = {k.encode(): v for k, v in {**FRAME_ZONES, **WORK_ZONES}.items()}
	out = {v: (array.array("q"), array.array("q")) for v in [*want.values(), *GPU_ZONES.values()]}
	for line in export(trace, "-u"):
		if key := want.get(line[:line.find(b",")]):
			f = line.split(b",", 6)
			if len(f) > 4 and f[3].isdigit() and f[4].isdigit():
				out[key][0].append(int(f[3]))
				out[key][1].append(int(f[4]))
	for line in export(trace, "-g"):
		f = line.rstrip(b"\n").rsplit(b",", 2)
		key = GPU_ZONES.get(f[0].partition(b",")[0].decode(errors="replace"))
		if key and len(f) == 3 and f[1].strip().isdigit() and f[2].strip().isdigit():
			out[key][0].append(int(f[1]))
			out[key][1].append(int(f[2]))
	for k, (s, d) in out.items():
		order = sorted(range(len(s)), key=s.__getitem__)
		out[k] = (array.array("q", (s[i] for i in order)), array.array("q", (d[i] for i in order)))
	return out


# ------------------------------------------------------------------------------------------------------------- a launch to numbers

LOG_TIME = re.compile(r"^\[(\d{4}-\d\d-\d\d \d\d:\d\d:\d\d\.\d{3})\]")


def spawn_times(log):
	"""real seconds at which the program's log says that a stream was started"""
	out = []
	for line in log.splitlines():
		if "CORI_STREAM_TEST ran 'stream.spawn" in line and (t := LOG_TIME.match(line)):
			out.append(datetime.datetime.strptime(t.group(1), "%Y-%m-%d %H:%M:%S.%f").timestamp())
	return out


class Counter:
	"""a number that only grows, sampled now and then, asked at any time"""
	def __init__(self, times, values):
		self.t, self.v = times, values

	def at(self, t):
		if not self.t or t < self.t[0] or t > self.t[-1]:
			return None
		i = min(bisect.bisect_right(self.t, t), len(self.t) - 1)
		t0, t1 = self.t[i - 1], self.t[i]
		return self.v[i - 1] + (self.v[i] - self.v[i - 1]) * ((t - t0) / (t1 - t0) if t1 > t0 else 0)

	def between(self, a, b):
		x, y = self.at(a), self.at(b)
		return None if x is None or y is None else y - x

	def added(self, quiet, lo, hi, margin=0.1):
		"""what a stream added on top of the quiet time before it"""
		if not quiet:
			return None
		rest, busy = self.between(*quiet), self.between(lo - margin, hi + margin)
		return None if rest is None or busy is None else busy - rest / (quiet[1] - quiet[0]) * (hi - lo + 2 * margin)


def counters_of(samples):
	t = [x + samples["real_minus_mono"] for x in samples["t"]]
	out = {name: Counter(t, values) for name, values in samples["groups"].items()}
	if samples["disk"]:
		out["disk"] = Counter(t, samples["disk"])
	if samples.get("ram"):
		total, grown = 0, []
		for x in samples["ram"]["bytes"]:
			total += x
			grown.append(total)
		out["ram"] = Counter([x + samples["real_minus_mono"] for x in samples["ram"]["t"]], grown)
	return out


def reduce_run(folder):
	"""reads trace.tracy and the samples of one launch, writes streams.json (numbers per stream) and frames.json.gz (every frame and update). Returns the content of streams.json"""
	run = read_json(os.path.join(folder, "run.json"))
	out = {"readable": False, "streams": []}
	try:
		if run["state"] == "died":
			raise OSError("the recording was cut off")
		trace = os.path.join(folder, "trace.tracy")
		messages, zones = read_messages(trace), read_zones(trace)
	except OSError:
		messages = []
	if not messages:
		write_json(os.path.join(folder, "streams.json"), out)
		return out
	out["readable"] = True

	# the streams: bursts of requests, matched with the spawns of the schedule
	bursts = []
	for m in (m for m in messages if m[1] == "LOAD requested"):
		if not bursts or m[0] - bursts[-1][-1] > 0.5:
			bursts.append([])
		bursts[-1].append(m[0])
	planned = run["schedule"]["streams"]
	bursts = [b[0] for b in bursts if b[0] > planned[0]["spawn"] - 1.5]
	shift = bursts[0] - planned[0]["spawn"] if bursts else 0.0   # trace time minus the program's own clock
	streams = []
	for i, p in enumerate(planned):
		s = {"n": i + 1, "phase": p["phase"], "counted": p["counted"], "want": p["textures"], "asked": 0, "loaded": 0, "failed": 0, "other_path": 0}
		streams.append(s)
		lo = next((b for b in bursts if abs(b - shift - p["spawn"]) < 1.0), None)
		if lo is None:
			continue
		mine = [m for m in messages if lo <= m[0] < p["clear"] + shift]
		done = [m for m in mine if m[1] == "LOADED"]
		s.update(asked=len({m[2] for m in mine if m[1] == "LOAD requested"}), loaded=len(done), failed=sum(m[1] == "LOAD FAILED" for m in mine), other_path=sum(m[3] != (p.get("path", run["path"]) == "v3") for m in done),
			lo=round(lo, 6), hi=round(done[-1][0], 6) if done else None, clear=round(p["clear"] + shift, 6))
	spawned = spawn_times(read(os.path.join(folder, "log.txt")))
	real = med([a - s["lo"] for a, s in zip(spawned, streams) if s.get("lo")]) if len(spawned) == len(streams) else None
	out["real_minus_trace"] = real
	samples = os.path.join(folder, "samples.json.gz")
	counters = counters_of(read_gz(samples)) if real is not None and os.path.exists(samples) else {}

	ms = lambda key: [(a / 1e9, b / 1e6) for a, b in zip(*zones[key])]
	frames = {k: ms(k) for k in ("array", "bar", "update")}
	# both: a frame's array writes and the BAR writes right behind them
	starts, frames["both"] = [a for a, _ in frames["bar"]], []
	pace = list(starts)   # when each frame begins to write: at its array writes, or at its BAR writes if nothing has changed
	for a, b in frames["array"]:
		i = bisect.bisect_left(starts, a + b / 1e3 - 2e-6)
		if i < len(starts) and starts[i] - a - b / 1e3 < 1e-3:
			frames["both"].append((a, b + frames["bar"][i][1]))
			pace[i] = a
	# a frame's length is the time between two starts on the render thread. The main thread's mark and the GPU's zone alternate between early and late at high frame rates although the frames come evenly.
	frames["frame"] = [(a, (b - a) * 1e3) for a, b in zip(pace, pace[1:])]
	index = {k: [a for a, _ in v] for k, v in frames.items()}
	out["acquire_p50"] = med([b for a, b in ms("acquire") if a > planned[0]["spawn"] + shift])

	def inside(key, a, b):
		return [d for _, d in frames[key][bisect.bisect_left(index[key], a):bisect.bisect_left(index[key], b)]]

	steps = [t for t, _ in run["schedule"]["steps"]]
	calm = []
	for s, p in zip(streams, planned):
		if not s.get("hi") or s["hi"] <= s["lo"]:
			continue
		lo, hi = s["lo"], s["hi"]
		quiet = (max((t for t in steps if t < p["spawn"]), default=0.0) + shift + (SETTLE if s["n"] > 1 else 2.0), lo - 0.03)
		quiet = quiet if quiet[1] - quiet[0] >= 0.2 else None
		seconds, gb = hi - lo, s["loaded"] * TEXTURE_BYTES / 1e9
		s.update(seconds=round(seconds, 4), quiet=[round(x, 4) for x in quiet] if quiet else None, gbps=round(gb / seconds, 4), drive_gbps=round(p.get("set_bytes", run["set_bytes"]) * s["loaded"] / s["want"] / seconds / 1e9, 4))
		for key in frames:
			for name, v in ((key, inside(key, lo + CUT, hi - 0.02 if key == "frame" else hi)), (key + "_quiet", inside(key, *quiet) if quiet else [])):
				if v:
					s[name + "_n"], s[name + "_p50"], s[name + "_p99"] = len(v), round(med(v), 4), round(pct(v, 0.99), 4)
				if name == "frame_quiet" and s["counted"]:
					calm += v
		for key in dict.fromkeys(WORK_ZONES.values()):
			first, last = (bisect.bisect_left(zones[key][0], int(x * 1e9)) for x in (lo, hi))
			# the line is one thread, everything else is spread over the texture workers
			s[key + "_share"] = round(sum(zones[key][1][first:last]) / 1e9 / seconds / (1 if key == "submits_held" else run["workers"]), 4)
		first, last = (bisect.bisect_left(zones["submits"][0], int(x * 1e9)) for x in (lo, hi))
		if last > first:
			v = zones["submits"][1][first:last]
			s.update(submits_n=len(v), submit_us_p50=round(med(v) / 1e3, 1), submit_us_p99=round(pct(v, 0.99) / 1e3, 1))
		if real is not None:
			a, b, q = lo + real, hi + real, [x + real for x in quiet] if quiet else None
			cpu = [counters[k].added(q, a, b) for k in ("workers", "line", "reads") if k in counters]
			if cpu and None not in cpu:
				s["cpu_s_per_gb"] = round(sum(cpu) / 1e9 / gb, 4)
			if "ram" in counters and (x := counters["ram"].added(q, a, b)) is not None:
				s["ram_per_byte"] = round(x / 1e9 / gb, 4)
			if "disk" in counters and (x := counters["disk"].between(a - 0.05, b + 0.05)) is not None:
				s["disk_gbps"] = round(x / seconds / 1e9, 4)
	if len(calm) > 100:
		limit = out["long_frame_ms"] = round(1.5 * med(calm), 3)
		for s in streams:
			if s.get("seconds"):
				s["long_frames"] = sum(x > limit for x in inside("frame", s["lo"] + CUT, s["hi"] - 0.02))
				s["long_frames_quiet"] = sum(x > limit for x in inside("frame", *s["quiet"])) if s["quiet"] else 0
	# how often the simulated game's update ran while nothing was loaded: 60 times a second
	spans = [s["quiet"] for s in streams if s.get("quiet")]
	if frames["update"] and spans:
		out["updates_per_second"] = round(sum(len(inside("update", *q)) for q in spans) / sum(b - a for a, b in spans), 2)
	out["streams"] = streams
	write_gz(os.path.join(folder, "frames.json.gz"), {k: [[round(a, 4) for a, _ in v], [round(b, 4) for _, b in v]] for k, v in frames.items() if v})
	write_json(os.path.join(folder, "streams.json"), out)
	return out
