"""launch.py: one launch of the program: what is prepared before it, what is sampled beside it, how it ends. bench.py decides which launches run."""
import ctypes, glob, json, os, re, shutil, signal, subprocess, threading, time

import common, presets
from common import ALIAS, RUN, SETS, TEXTURES, read, write_gz, write_json
from presets import PCS, PRESETS

EVERY = 0.047   # seconds between two samples. Not 0.05: three updates of the game are 0.05 too, then every sample would hit the same moment of an update
LINK = os.path.join(TEXTURES, "set")   # the textures' json files point through this link. It leads to one of the sets and changes from launch to launch
LIBC = ctypes.CDLL(None)


def die_with_us():
	"""in a child before it starts: when this script is killed, the child goes too"""
	LIBC.prctl(1, signal.SIGKILL, 0, 0, 0)


def start(command, **more):
	return subprocess.Popen(command, stdin=subprocess.DEVNULL, start_new_session=True, preexec_fn=die_with_us, **more)


def kill(p):
	if p and p.poll() is None:
		try:
			os.killpg(p.pid, signal.SIGKILL)
		except OSError:
			p.kill()
		p.wait(30)


def output_of(*command):
	try:
		return subprocess.run(command, capture_output=True, text=True, errors="replace", timeout=20, stdin=subprocess.DEVNULL, env=dict(os.environ, LC_ALL="C")).stdout
	except (OSError, subprocess.TimeoutExpired):
		return ""


def already_running():
	"""copies of the program that run already. Their main thread calls itself Main, so the name is no help"""
	out = []
	for p in glob.glob("/proc/[0-9]*/exe"):
		try:
			if os.path.basename(os.readlink(p)).split(" ")[0] == "Snowflake":
				out.append(int(p.split("/")[2]))
		except OSError:
			pass
	return out


# ------------------------------------------------------------------------------------------------------------------- beside the program

class Sampler(threading.Thread):
	"""20 times a second: the CPU time of the program's threads and what the drive has delivered"""
	GROUPS = (("TbbWorker", "workers"), ("Streaming", "line"), ("iou-", "reads"), ("Render", "render"), ("Tracy", "tracy"))   # iou-: threads of the kernel that help with the reads

	def __init__(self, pid, disk, cpu):
		super().__init__(daemon=True)
		self.pid, self.cpu, self.disk, self.done = pid, cpu, f"/sys/block/{disk}/stat" if disk else None, threading.Event()
		self.t, self.sum = [], dict.fromkeys([g for _, g in self.GROUPS] + ["main", "other"], 0)
		self.rows, self.bytes, self.threads = {g: [] for g in self.sum}, [], {}

	def group(self, tid, name):
		return "main" if tid == str(self.pid) else next((g for start, g in self.GROUPS if name.startswith(start)), "other")

	def look(self):
		now, folder = time.monotonic(), f"/proc/{self.pid}/task"
		for tid in os.listdir(folder):
			try:
				th = self.threads.get(tid)
				if th is None:
					th = self.threads[tid] = {"file": os.open(f"{folder}/{tid}/schedstat", os.O_RDONLY), "ns": 0, "group": "other", "looks": 0}
				ns = int(os.pread(th["file"], 64, 0).split()[0])
				if th["looks"] < 40:   # threads get their names after they start
					group = self.group(tid, read(f"{folder}/{tid}/comm").strip())
					self.sum[th["group"]] -= th["ns"]
					self.sum[group] += th["ns"]
					th["group"] = group
				th["looks"] += 1
				self.sum[th["group"]] += ns - th["ns"]
				th["ns"] = ns
			except (OSError, IndexError, ValueError):
				continue
		self.t.append(now)
		for g, v in self.sum.items():
			self.rows[g].append(v)
		if self.disk:
			self.bytes.append(int(read(self.disk).split()[2]) * 512)

	def run(self):
		if self.cpu is not None:
			os.sched_setaffinity(0, {self.cpu})   # this thread only
		begin, n = time.monotonic(), 0
		while not self.done.is_set():
			try:
				self.look()
			except OSError:   # the program is gone
				break
			n = max(n + 1, int((time.monotonic() - begin) / EVERY) + 1)
			self.done.wait(max(0.0, begin + n * EVERY - time.monotonic()))
		for th in self.threads.values():
			os.close(th["file"])

	def result(self):
		self.done.set()
		self.join(5)
		return {"real_minus_mono": time.time() - time.monotonic(), "t": self.t, "groups": self.rows, "disk": self.bytes}


def ram_events():
	"""{event for perf: bytes per count}: reads and writes of all memory controllers together"""
	base = "/sys/bus/event_source/devices"
	if os.path.exists(base + "/amd_df"):   # Zen 1 to 3
		return {f"amd_df/dram_channel_data_controller_{i}/": 32 for i in range(4)}
	out = {}
	for pmu in sorted(glob.glob(base + "/uncore_imc_free_running*")):   # Intel, perf prints MiB
		out.update({f"{os.path.basename(pmu)}/data_{what}/": 1 << 20 for what in ("read", "write") if os.path.exists(f"{pmu}/events/data_{what}")})
	return out


class Ram(threading.Thread):
	"""perf stat on the memory controllers. perf counts the time from its own start; the smallest distance between a line's arrival and its time gives that start"""
	def __init__(self, events, cpu):
		super().__init__(daemon=True)
		self.events, self.rows, self.begin = events, {}, None
		pin = ["taskset", "-c", str(cpu)] if cpu is not None else []
		self.p = start(pin + ["perf", "stat", "-a", "-x,", "-I", str(int(EVERY * 1000)), "-e", ",".join(events)], stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True, env=dict(os.environ, LC_ALL="C"))
		self.start()

	def run(self):
		for line in self.p.stderr:
			now, f = time.monotonic(), line.strip().split(",")
			event = next((x for x in f if x in self.events), None)
			try:
				t, value = float(f[0]), float(f[1]) * self.events[event]
			except (ValueError, IndexError, KeyError):
				continue
			self.rows[t] = self.rows.get(t, 0.0) + value
			self.begin = min(self.begin or now, now - t)

	def result(self):
		self.p.send_signal(signal.SIGINT)
		self.join(5)
		kill(self.p)
		times = sorted(self.rows)
		return {"t": [round(self.begin + t, 6) for t in times], "bytes": [round(self.rows[t]) for t in times]} if times else None


class Card(threading.Thread):
	"""NVIDIA only, once a second: link, clocks, temperature"""
	FIELDS = ("pcie.link.gen.current", "pcie.link.width.current", "clocks.gr", "clocks.mem", "temperature.gpu", "power.draw")

	def __init__(self):
		super().__init__(daemon=True)
		self.rows = []
		self.p = start(["nvidia-smi", "--query-gpu=" + ",".join(self.FIELDS), "--format=csv,noheader,nounits", "-lms", "1000"], stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
		self.start()

	def run(self):
		for line in self.p.stdout:
			try:
				self.rows.append([time.time()] + [float(x) for x in line.split(",")])
			except ValueError:
				pass

	def result(self, begin, end):
		kill(self.p)
		self.join(5)
		rows = [r[1:] for r in self.rows if begin <= r[0] <= end]
		return {name: [min(r[i] for r in rows), max(r[i] for r in rows)] for i, name in enumerate(self.FIELDS)} if rows else None


def niri(pid, output):
	"""the compositor niri doesn't cover the screen with the window by itself"""
	for _ in range(100):
		windows = json.loads(output_of("niri", "msg", "-j", "windows") or "[]")
		mine = [w for w in windows if w.get("pid") == pid] or [w for w in windows if "Snowflake" in f"{w.get('title')} {w.get('app_id')}" and "satellite" in read(f"/proc/{w.get('pid')}/cmdline")]
		if mine:
			if output:
				output_of("niri", "msg", "action", "move-window-to-monitor", "--id", str(mine[0]["id"]), output)
			output_of("niri", "msg", "action", "fullscreen-window", "--id", str(mine[0]["id"]))
			return
		time.sleep(0.1)


# --------------------------------------------------------------------------------------------------------------------- the launch

class Launcher:
	def __init__(self, pc, binary, env, output):
		"""env: more variables for the program on this PC. output: name of the screen, for niri"""
		self.pc, self.binary, self.env, self.output = pc, binary, env, output
		self.cpu = PCS[pc]["helper_cpu"] if PCS[pc]["helper_cpu"] in os.sched_getaffinity(0) else None
		self.niri = bool(os.environ.get("NIRI_SOCKET"))
		self.events = ram_events()
		if self.events and "dram" not in (test := output_of("perf", "stat", "-a", "-x,", "-o", "/dev/stdout", "-e", ",".join(self.events), "--", "sleep", "0.1")) and "data_read" not in test:
			self.events = {}   # perf is missing or may not read them
		# the program looks for ../fsgame.json from the folder it starts in. So it gets its own settings and logs there, yours stay as they are. The assets are the repository's
		self.cwd = os.path.join(RUN, "bin")
		self.settings = os.path.join(RUN, "userdata", "settings", "cvars.json")
		os.makedirs(self.cwd, exist_ok=True)
		os.makedirs(os.path.dirname(self.settings), exist_ok=True)
		to = lambda folder: os.path.relpath(folder, self.cwd)
		write_json(os.path.join(RUN, "fsgame.json"), {"paths": [{"alias": name, "path": to(folder), "root": "BIN"} for name, folder in {**ALIAS, "APP_ROOT": RUN, "USER_DATA": os.path.join(RUN, "userdata")}.items() if name != "BIN"]})
		self.app = self.capture = None

	def environment(self, preset, schedule):
		p = PRESETS[preset]
		keep = ("HOME", "PATH", "USER", "LANG", "DISPLAY", "WAYLAND_DISPLAY", "XAUTHORITY", "DBUS_SESSION_BUS_ADDRESS", "NIRI_SOCKET")
		env = {k: x for k, x in os.environ.items() if k in keep or k.startswith("XDG_")}
		env.update(CORI_STREAM_TEST=common.steps_text(schedule), CORI_LOW_WORKERS=str(p.get("workers", presets.WORKERS)), LC_NUMERIC="C",
			TRACY_NO_SYS_TRACE="1", TRACY_SYMBOL_OFFLINE_RESOLVE="1",   # "light Tracy": zones only, no sampling and no context switches
			TRACY_ONLY_LOCALHOST="1", TRACY_ONLY_IPV4="1",              # both or none: with the first alone it listens on ::1, where tracy-capture doesn't look
			SDL_VIDEO_DRIVER="x11", VK_LOADER_LAYERS_DISABLE="~implicit~")
		nvidia = sorted(glob.glob("/usr/share/vulkan/icd.d/nvidia_icd*.json"))
		if nvidia:
			env["VK_DRIVER_FILES"] = ":".join(nvidia)   # not the graphics part of the CPU. All of them, one can be the 32-bit driver, which the loader skips
		for more in (presets.ENV, PCS[self.pc]["env"], self.env, p.get("env", {})):
			env.update({k: x for k, x in more.items() if x is not None})
			for k in [k for k, x in more.items() if x is None]:
				env.pop(k, None)
		return env

	def launch(self, preset, texture_set, pass_no, streams, slower, out):
		"""starts the program once, leaves run.json, log.txt, samples.json.gz and trace.tracy in the folder out"""
		os.makedirs(out)
		p, schedule = PRESETS[preset], common.schedule_of(preset, self.pc, pass_no, streams, slower)
		settings, env = {**common.settings_of(preset, self.pc), "rc.StartBorderless": "false" if self.niri else "true"}, self.environment(preset, schedule)
		files = glob.glob(os.path.join(SETS, texture_set, "TestTex_*", "textures", "*.ctex"))
		info = {"preset": preset, "path": p["path"], "set": texture_set, "pass": pass_no, "pc": self.pc, "workers": int(env["CORI_LOW_WORKERS"]), "about": p["about"], "game": p.get("game", True), "schedule": schedule, "settings": settings,
			"env": {k: x for k, x in env.items() if re.match("CORI_|TRACY|SDL|VK_|RADV", k) and k != "CORI_STREAM_TEST"}, "set_bytes": sum(map(os.path.getsize, files)) * schedule["streams"][0]["textures"] // len(files)}
		write_json(self.settings, settings)
		point(LINK, os.path.relpath(os.path.join(SETS, texture_set), TEXTURES))
		disk = disk_of(os.path.join(SETS, texture_set))
		log = os.path.join(out, "log.txt")
		busy, begin = cpu_busy(), time.monotonic()
		info["started"] = time.time()
		sampler = ram = card = None
		try:
			with open(log, "wb") as f:
				self.app = start([self.binary], cwd=self.cwd, stdout=f, stderr=subprocess.STDOUT, env=env)
			pin = ["taskset", "-c", str(self.cpu)] if self.cpu is not None else []
			self.capture = start(pin + [common.tool("tracy-capture"), "-o", os.path.join(out, "trace.tracy"), "-f", "-a", "127.0.0.1"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
			sampler = Sampler(self.app.pid, disk, self.cpu)
			sampler.start()
			ram = Ram(self.events, self.cpu) if self.events else None
			card = Card() if shutil.which("nvidia-smi") else None
			if self.niri:
				threading.Thread(target=niri, args=(self.app.pid, self.output), daemon=True).start()
			info["state"] = self.wait_for(log, schedule, info)
			info["ended"] = time.time()
			info["other_programs_cores"] = max(0.0, round((cpu_busy() - busy - sum(sampler.sum.values()) / 1e9) / (time.monotonic() - begin), 2))   # roughly, the two are not counted the same way
			self.capture.send_signal(signal.SIGINT)   # it stops listening and saves
			try:
				self.capture.wait(10 if info["state"] == "died" else 60)
			except subprocess.TimeoutExpired:
				pass
		finally:
			samples = sampler.result() if sampler else {}
			if ram:
				samples["ram"] = ram.result()
			if card:
				info["card"] = card.result(info["started"] + schedule["streams"][0]["spawn"], time.time() - 1)
			kill(self.capture)
			kill(self.app)   # it has nothing to save
			self.app = self.capture = None
		write_gz(os.path.join(out, "samples.json.gz"), samples)
		with open(log, "r+", errors="replace") as f:
			text = common.without_home(f.read())
			f.seek(0)
			f.truncate()
			f.write(text)
		write_json(os.path.join(out, "run.json"), json.loads(common.without_home(json.dumps(info))))

	def wait_for(self, log, schedule, info):
		"""until all steps ran: done, died or hung"""
		steps, seen, ran, moved = schedule["steps"], 0, 0, time.monotonic()
		while True:
			time.sleep(0.25)
			with open(log, "rb") as f:
				f.seek(seen)
				new = f.read()
			new = new[:new.rfind(b"\n") + 1]
			seen += len(new)
			if n := new.count(b"CORI_STREAM_TEST ran '") + new.count(b"CORI_STREAM_TEST step '"):
				ran, moved = ran + n, time.monotonic()
			if ran and "render_fifo" not in info:
				self.look_at_threads(info)
			if self.app.poll() is not None:
				info["exit"] = self.app.returncode
				return "died"
			if ran >= len(steps):
				time.sleep(max(0.0, schedule["seconds"] - steps[-1][0]))
				return "done"
			if time.monotonic() - moved > (steps[ran][0] - steps[ran - 1][0] + 30 if ran else 60):
				return "hung"

	def look_at_threads(self, info):
		"""what can only be seen while the program runs: the render thread's priority and the layers. Moves Tracy's threads out of the way"""
		info["render_fifo"], info["layers"] = None, sorted(set(re.findall(r"[^/\s]*(?:VkLayer|khronos_validation|MangoHud)[^/\s]*", read(f"/proc/{self.app.pid}/maps"))))
		for t in glob.glob(f"/proc/{self.app.pid}/task/*"):
			name, tid = read(t + "/comm").strip(), int(os.path.basename(t))
			try:
				if name == "Render":
					info["render_fifo"] = os.sched_getscheduler(tid) & 0xff == os.SCHED_FIFO
				elif name.startswith("Tracy") and self.cpu is not None:
					os.sched_setaffinity(tid, {self.cpu})
			except OSError:
				pass


def point(link, target):
	"""a link to target, whole or not at all"""
	if os.path.islink(link) and os.readlink(link) == target:
		return
	if os.path.lexists(link) and not os.path.islink(link):
		raise SystemExit(f"STOPPED: {link} should be a link, but something else is there.")
	os.symlink(target, link + ".new")
	os.replace(link + ".new", link)


def cpu_busy():
	"""seconds that all cpus of this PC have worked since its start"""
	v = [int(x) for x in read("/proc/stat").split("\n", 1)[0].split()[1:9]]
	return (sum(v) - v[3] - v[4]) / os.sysconf("SC_CLK_TCK")


def disk_of(folder):
	"""the drive below a folder, like nvme0n1"""
	source = output_of("findmnt", "-nvo", "SOURCE", "-T", os.path.realpath(folder)).strip()
	rows = [line.split() for line in output_of("lsblk", "-nsro", "NAME,TYPE", source).splitlines()]
	return next((r[0] for r in rows if r[-1:] == ["disk"]), None)
