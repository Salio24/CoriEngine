"""bench.py: runs presets of the streaming with the repository's own build and writes tables. Started by run.sh.

  ./run.sh list                              suites and presets, and how long they take
  ./run.sh --build <folder> --pc <name> show  a suite. Or several, or single presets, or "all"
  ./run.sh continue                          finishes the round that was interrupted last
  ./run.sh summary [round's folder]          writes the tables once more
  ./run.sh unpack [archive] [set ...]        makes the texture sets out of the archive, once per PC
  ./run.sh pack [archive] [set ...]          makes the archive out of the sets that are here

--build, --pc, --output and --env are remembered in Snowflake/userdata/stream_bench/pc.json, so they are only needed once."""
import argparse, datetime, glob, hashlib, os, random, re, resource, shutil, signal, socket, subprocess, sys

import check, common, launch, presets, summary, textures
from common import HOME, REPO, RESULTS, SETS, read, read_json, write_json
from presets import DEFAULT_SET, KEEP_TRACES, NOT_IN_ALL, PCS, PRESETS, SUITES

BESIDE = 9   # seconds that a launch takes besides its schedule
now = datetime.datetime.now


def say(text=""):
	print(text, flush=True)


def stop(text):
	raise SystemExit("STOPPED: " + text)


def arguments():
	a = argparse.ArgumentParser(prog="./run.sh", description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
	a.add_argument("words", nargs="*", metavar="suite or preset")
	a.add_argument("--build", help="folder with the program, like Snowflake/bin/cmake-build-profiling. It has to be built with Tracy")
	a.add_argument("--pc", choices=PCS, help="which settings of presets.py fit this PC")
	a.add_argument("--output", help="name of the screen for the window, only with the compositor niri")
	a.add_argument("--env", action="append", metavar="NAME=VALUE", help="a variable that the program needs on this PC, e.g. VK_DRIVER_FILES=... NAME= takes it away again")
	a.add_argument("--passes", type=int, default=4, help="every preset runs so many times, in a new order each time (4)")
	a.add_argument("--streams", type=int, default=presets.STREAMS, help=f"streams per launch that count ({presets.STREAMS})")
	a.add_argument("--set", help="another texture set for all presets")
	a.add_argument("--keep-traces", action="store_true", help="keep Tracy's recording of every launch, not only the first one or three of each preset (45 MB each)")
	a.add_argument("--anyway", action="store_true", help="continue a round although the program or a preset has changed since")
	a.add_argument("--show", action="store_true", help="only print the settings and steps")
	return a.parse_args()


def chosen(words, pc):
	"""the presets behind suites, presets and "all", each once"""
	names = []
	for w in words:
		if w == "all":
			names += [n for s, (_, some) in SUITES.items() if s not in NOT_IN_ALL for n in some]
		elif w in SUITES:
			names += SUITES[w][1]
		elif w in PRESETS:
			names.append(w)
		else:
			stop(f"there is no suite or preset '{w}'. ./run.sh list shows them.")
	return [n for n in dict.fromkeys(names) if PRESETS[n].get("pc", pc) == pc]


def seconds_of(names, pc, passes, streams=presets.STREAMS):
	return passes * sum(common.schedule_of(n, pc, 1, streams)["seconds"] + BESIDE for n in names)


def show_list(pc):
	for suite, (about, some) in SUITES.items():
		names = chosen([suite], pc)
		say(f"{suite}: {about}" + (" (not in 'all')" if suite in NOT_IN_ALL else ""))
		say(f"  {len(names)} presets, {seconds_of(names, pc, 4) / 60:.0f} minutes with 4 passes" + (f". {len(some) - len(names)} of its presets don't run on the {pc}" if len(names) < len(some) else ""))
		for n in some if suite != "reads" else some[:2]:
			say(f"    {n:22} {PRESETS[n]['about']}" + (f" ({PRESETS[n]['set']})" if "set" in PRESETS[n] else ""))
		if suite == "reads":
			say("    ... and so on")
	say(f"all: {len(chosen(['all'], pc))} presets, {seconds_of(chosen(['all'], pc), pc, 4) / 3600:.1f} hours with 4 passes")


# ------------------------------------------------------------------------------------------------------------- before the first launch

def program_in(folder):
	"""the program of a build folder, if it can be measured"""
	path = os.path.abspath(os.path.join(folder, "Snowflake"))
	if not os.path.exists(path):   # also as seen from the repository's top
		path = os.path.abspath(os.path.join(REPO, folder, "Snowflake"))
	if not os.path.exists(path):
		stop(f"there is no program 'Snowflake' in {folder}.")
	with open(path, "rb") as f:
		data = f.read()
	if b"TRACY_NO_SYS_TRACE" not in data:
		stop(f"the build in {folder} has no Tracy, so nothing can be measured. Please build with -DCORI_ENABLE_TRACY_PROFILER=ON, that is cmake-build-profiling.")
	if b"CORI_STREAM_TEST" not in data or b"Container load writes" not in data:
		stop(f"the build in {folder} is older than the stream test. Please build it again.")
	return path, hashlib.sha256(data).hexdigest()[:12]


def check_pc(names, sets, pc, need_gb):
	"""stops if the numbers would be of no use"""
	if not (os.environ.get("DISPLAY") or os.environ.get("WAYLAND_DISPLAY")):
		stop("there is no screen to draw on.")
	for t in ("tracy-capture", "tracy-csvexport"):
		if not common.tool(t):
			stop(f"{t} is missing. BuildTracy.sh builds it.")
	if running := launch.already_running():
		stop(f"the program is running already (process {running[0]}). Please close it.")
	if wrong := check.wrong_settings(names, pc):
		stop("the engine doesn't take these settings:\n  " + "\n  ".join(wrong[:10]))
	for s in sets:
		folder = os.path.join(SETS, s)
		copies = [len(glob.glob(os.path.join(folder, f"TestTex_4k_{i:02}", "textures", "*.ctex"))) for i in range(PCS[pc]["copies"])]
		if copies != [common.MATERIALS] * len(copies):
			stop(f"the texture set {s} is missing or not complete in {SETS}. ./run.sh unpack makes it.")
	with socket.socket() as s:
		s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
		try:
			s.bind(("127.0.0.1", 8086))
		except OSError:
			stop("another program uses port 8086, Tracy needs it.")
	if resource.getrlimit(resource.RLIMIT_RTPRIO)[1] == 0:
		stop("the render thread can't get its real-time priority here (ulimit -r is 0). sudo Tools/profiling-env.sh install allows it, after the next login.")
	if any(read(p + "/type").strip() == "Mains" and read(p + "/online").strip() == "0" for p in glob.glob("/sys/class/power_supply/*")):
		stop("the PC runs on battery.")
	if shutil.disk_usage(HOME).free < 1e9 * need_gb:
		stop(f"the results need about {need_gb:.1f} GB in {HOME}.")


def facts(program, sha, env, texture_set):
	"""what this PC is, for system.txt"""
	some = lambda path: read(path).strip()
	sets = os.path.join(SETS, texture_set)
	disk, git = launch.disk_of(sets), lambda *x: launch.output_of("git", "--no-optional-locks", "-C", REPO, *x).strip()
	dev = f"/sys/block/{disk}/device"
	system, cpu = re.search(r"PRETTY_NAME=.?([^\"\n]*)", read("/etc/os-release")) or [0, "?"], re.search(r"model name\s*:\s*(.*)", read("/proc/cpuinfo")) or [0, "?"]
	yield "system", f"{system[1]}, kernel {os.uname().release}"
	yield "cpu", f"{cpu[1]}, {os.cpu_count()} threads, governor {some('/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor')}, {some('/sys/devices/system/cpu/cpu0/cpufreq/energy_performance_preference') or '-'}"
	if shutil.which("powerprofilesctl"):
		yield "power profile", launch.output_of("powerprofilesctl", "get").strip()
	if shutil.which("nvidia-smi"):
		yield "graphics card", launch.output_of("nvidia-smi", "--query-gpu=name,driver_version,memory.total", "--format=csv,noheader").strip()
	for p in glob.glob("/sys/class/drm/card*/device/power_dpm_force_performance_level"):
		yield "clocks of the AMD graphics", some(p)
	yield "drive", f"{some(dev + '/model')}, {some(dev + '/device/current_link_speed')} x{some(dev + '/device/current_link_width')}, {launch.output_of('findmnt', '-no', 'FSTYPE', '-T', os.path.realpath(sets)).strip()}"
	yield "program", f"{program if os.path.relpath(program, REPO).startswith('..') else os.path.relpath(program, REPO)}, sha256 {sha}, repository at {git('rev-parse', '--short', 'HEAD')}{' with changes' if git('status', '--porcelain', '--untracked-files=no') else ''}"
	yield "more variables", ", ".join(f"{k}={x}" for k, x in env.items()) or "none"


# -------------------------------------------------------------------------------------------------------------------------- a round

def inputs(names, pc, sha, env, streams):
	"""what has to stay the same until a round is finished"""
	return {"program": sha, "variables": env, "presets": {n: [common.settings_of(n, pc), PRESETS[n].get("workers", presets.WORKERS), PRESETS[n].get("env", {}), common.steps_text(common.schedule_of(n, pc, 1, streams))] for n in names if n in PRESETS}}


def what_changed(old, new, names):
	out = [f"the {k}" for k in ("program", "variables") if old[k] != new[k]]
	return out + [f"the preset {n}" for n in names if old["presets"].get(n) != new["presets"].get(n)]


def make_plan(names, args, pc):
	runs = []
	for p in range(1, args.passes + 1):
		row = [{"id": f"{p}-{n}", "preset": n, "set": args.set or PRESETS[n].get("set", DEFAULT_SET), "pass": p} for n in names]
		random.Random((p + 1) // 2).shuffle(row)   # a drift of the PC doesn't hit the same presets every time: a new order for every second pass, and the pass after it runs backwards
		if p % 2 == 0:
			row.reverse()
		runs += row
	return {"words": args.words, "pc": pc, "passes": args.passes, "streams": args.streams, "keep_traces": args.keep_traces, "slower": {}, "runs": runs}


def one(launcher, folder, plan, r):
	"""a launch, with a second try, or more as long as the textures only need more time. Its folder only gets its name when it is complete"""
	out, new = os.path.join(folder, "runs", r["id"]), os.path.join(folder, "runs", "unfinished")
	for attempt in range(1, 5):
		shutil.rmtree(new, ignore_errors=True)
		launcher.launch(r["preset"], r["set"], r["pass"], plan["streams"], plan["slower"].get(r["preset"], 1), new)
		line, bad = check.check_run(new)
		say("      " + line)
		with open(os.path.join(folder, "launches.txt"), "a") as f:
			f.write(f"{now():%F %T} pass {r['pass']} {line}\n")
		if not bad:
			break
		if check.too_slow(new):
			plan["slower"][r["preset"]] = 2 * plan["slower"].get(r["preset"], 1)
			write_json(os.path.join(folder, "plan.json"), plan)
			say("      the textures get twice the time from now on")
		elif attempt > 1:
			break
	r["valid"] = not bad
	have = sum(bool(x.get("valid")) and x["preset"] == r["preset"] and x is not r for x in plan["runs"])
	if not bad and have >= KEEP_TRACES.get(r["preset"], 1) and not plan["keep_traces"]:
		os.unlink(os.path.join(new, "trace.tracy"))
	shutil.rmtree(out, ignore_errors=True)
	os.replace(new, out)
	os.sync()   # the plan only calls it done when its files are on the drive
	write_json(os.path.join(folder, "plan.json"), plan)


def run_round(launcher, folder, plan):
	os.makedirs(os.path.join(folder, "runs"), exist_ok=True)
	write_json(os.path.join(folder, "plan.json"), plan)
	todo = [r for r in plan["runs"] if "valid" not in r]
	awake = launch.start(["systemd-inhibit", "--what=idle:sleep", "--who=stream bench", "--why=The bench is measuring", "sleep", "infinity"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL) if shutil.which("systemd-inhibit") else None
	if launcher.niri:
		launch.output_of("niri", "msg", "action", "power-on-monitors")
	try:
		for i, r in enumerate(todo):
			left = sum(seconds_of([x["preset"]], plan["pc"], 1, plan["streams"]) for x in todo[i:])
			say(f"{now():%H:%M} {len(plan['runs']) - len(todo) + i + 1} of {len(plan['runs'])}, done at about {now() + datetime.timedelta(seconds=left):%H:%M}: {r['preset']}, pass {r['pass']}")
			one(launcher, folder, plan, r)
			if i + 1 == len(todo) or todo[i + 1]["pass"] != r["pass"]:
				summary.make(folder)
	except KeyboardInterrupt:
		say("Stopped. ./run.sh continue goes on.")
		shutil.rmtree(os.path.join(folder, "runs", "unfinished"), ignore_errors=True)
		summary.make(folder)
		return 130
	finally:
		launch.kill(awake)
	bad = sum(not r["valid"] for r in plan["runs"])
	say()
	say(read(os.path.join(folder, "summary.txt"), "No launch was valid, so there are no tables.\n"))
	say(f"{len(plan['runs']) - bad} of {len(plan['runs'])} launches are valid. Everything is in {folder}")
	return int(bad > 0)


def main():
	# started with & from some shells, Ctrl+C's signal is blocked, and every program started here would inherit that. Then the capture never hears that it should end
	signal.pthread_sigmask(signal.SIG_UNBLOCK, {signal.SIGINT, signal.SIGTERM})
	signal.signal(signal.SIGINT, signal.default_int_handler)
	signal.signal(signal.SIGTERM, signal.default_int_handler)
	args = arguments()
	mine_file = os.path.join(HOME, "pc.json")
	mine = read_json(mine_file, {})
	word = args.words[0] if args.words else "list"
	if word in ("unpack", "pack"):
		archive = [os.path.abspath(w) for w in args.words[1:] if w.endswith(".tar")] or [textures.ARCHIVE]
		return getattr(textures, word)(archive[0], [w for w in args.words[1:] if not w.endswith(".tar")], say, stop)
	if word == "summary":
		for folder in args.words[1:] or sorted(glob.glob(os.path.join(RESULTS, "*", "")))[-1:]:
			summary.make(folder)
			say(read(os.path.join(folder, "summary.txt")))
		return 0

	mine.update({k: v for k, v in (("build", args.build), ("pc", args.pc), ("output", args.output)) if v})
	if args.build:
		mine["build"] = os.path.dirname(program_in(args.build)[0])
	env = {**mine.get("env", {}), **dict(x.partition("=")[::2] for x in args.env or [])}
	mine["env"] = {k: os.path.expanduser(v) for k, v in env.items() if v}
	pc = mine.get("pc") or (stop("which PC is this? Please add --pc " + " or --pc ".join(PCS)) if word != "list" else "desktop")
	if word == "list":
		return show_list(pc)
	folder = plan = None
	if word == "continue":
		folder = next((f for f in sorted(glob.glob(os.path.join(RESULTS, "*", "")), reverse=True) if any("valid" not in r for r in (read_json(f + "plan.json", {}) or {}).get("runs", []))), None) or stop("no round is open.")
		plan = read_json(folder + "plan.json")
		pc, names = plan["pc"], list(dict.fromkeys(r["preset"] for r in plan["runs"]))
		if gone := [n for n in names if n not in PRESETS]:
			stop(f"this round needs the preset {gone[0]}, which is no longer in presets.py. Move its folder away or bring the preset back.\n  {folder}")
	else:
		names = chosen(args.words, pc) or stop(f"none of these presets runs on the {pc}.")
		plan = make_plan(names, args, pc)
	if args.show:
		base = {**presets.BASE, **PCS[pc]["settings"]}
		for n in names:
			say(f"{n}: {PRESETS[n]['about']}\n  workers {PRESETS[n].get('workers', presets.WORKERS)}, " + ", ".join(f"{k} {x}" for k, x in common.settings_of(n, pc).items() if base.get(k) != x))
			say("  " + common.steps_text(common.schedule_of(n, pc, 1, args.streams)))
		return 0
	if not mine.get("build"):
		stop("which build? Please add --build Snowflake/bin/cmake-build-profiling")
	program, sha = program_in(mine["build"])
	uses = inputs(names, pc, sha, mine["env"], plan["streams"])
	if folder and any(r.get("valid") for r in plan["runs"]) and plan.get("uses") and not args.anyway and (changed := what_changed(plan["uses"], uses, names)):
		stop(f"since this round began, {', '.join(changed[:3])}{' and more' if len(changed) > 3 else ''} changed, so its launches would no longer fit together.\n  {folder}\n  Start a new round, or add --anyway. To never see it again with continue, move its folder away.")
	plan["uses"] = uses
	for d in (SETS, RESULTS):
		os.makedirs(d, exist_ok=True)
	check_pc(names, sorted({r["set"] for r in plan["runs"]}), pc, 0.5 + 0.05 * (len(plan["runs"]) if plan["keep_traces"] else sum(KEEP_TRACES.get(n, 1) for n in names)))
	write_json(mine_file, mine)
	folder = folder or os.path.join(RESULTS, f"{now():%F-%H%M%S}-{'-'.join(args.words)[:40]}")
	os.makedirs(folder, exist_ok=True)
	text = "".join(f"{k}: {v}\n" for k, v in facts(program, sha, mine["env"], plan["runs"][0]["set"]))
	with open(os.path.join(folder, "system.txt"), "a") as f:
		f.write(common.without_home(f"== {now():%F %T}\n{text}"))
	say(text)
	return run_round(launch.Launcher(pc, program, mine["env"], mine.get("output")), folder, plan)


if __name__ == "__main__":
	sys.exit(main())
