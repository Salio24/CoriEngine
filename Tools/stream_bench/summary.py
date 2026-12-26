"""summary.py: the tables of a round. summary.txt is for reading, streams.csv has one row per stream with everything that was measured."""
import bisect, csv, glob, os, re

import common
from common import med, pct, read, read_json
from presets import PRESETS

KEYS = ("array", "bar", "both", "update", "frame")

WORDS = """Words
  stream         {textures} textures of 16 MiB, loaded once. The first stream of a launch only warms up and doesn't count.
  no stream      the same launches between their streams.
  a / b          a: the middle, b: 99 of 100 are shorter. All times are in ms, if nothing else is said.
  array writes   the frame changes its data in normal memory. BAR writes: it packs the changes and writes them over the bus into the graphics card's memory. both: one frame's two together.
  update         the simulated game's update, 60 times a second.
  frame          from the start of one frame's array writes on the render thread to the start of the next one's. over 1.5 x: share of the frames that are longer than 1.5 times the middle without a stream.
  drive GB/s     what the drive delivers, the files are smaller than the textures.
  CPU s per GB   CPU time of the texture workers, the streaming line and the kernel's read threads that a stream adds, per GB of textures. The game runs on the same workers and gets slower beside a stream,
                 that is in here too: compare rows with the same game.
  RAM            bytes of memory traffic, reads and writes, that a stream adds per byte of texture. "-": no counters on this PC.
                 On a Ryzen 3000 the counters miss half of what the graphics card reads from v1's staging (calibrated: 0.52 bytes per byte). The table shows them as they are: add 0.5 to v1 before you compare it with v3.
  submits held   share of the stream in which the streaming line holds its submits back. workers held and the other waits: shares of the workers' time, all workers together.
  one submit     how long the graphics card needs for it, in microseconds.
  game's price   speed that is lost by also waiting for the game's update, from the two halves of the same launches: the middle (smallest to largest launch)."""


class Row:
	"""all counted streams of one preset and phase"""
	def __init__(self, preset, phase, run):
		self.preset, self.phase, self.run, self.streams, self.launches = preset, phase, run, [], []
		self.beside, self.quiet = {k: [] for k in KEYS}, {k: [] for k in KEYS}

	def add(self, folder, s, frames):
		self.streams.append(s)
		self.launches.append(folder)
		for k in KEYS:
			t, d = frames.get(k, ([], []))
			cut = lambda a, b: d[bisect.bisect_left(t, a):bisect.bisect_left(t, b)]
			self.beside[k] += cut(s["lo"] + common.CUT, s["hi"] - 0.02 if k == "frame" else s["hi"])
			if s.get("quiet"):
				self.quiet[k] += cut(*s["quiet"])

	def mid(self, key):
		return med([s.get(key) for s in self.streams])

	@property
	def name(self):
		return self.preset + (f", {self.phase}" if self.phase else "")


num = lambda x, form=".2f": "-" if x is None else format(x, form)
two = lambda v, form=".2f": f"{num(med(v), form)} / {num(pct(v, 0.99), form)}" if v else "-"
share = lambda x: "-" if x is None else f"{100 * x:.0f} %"


def table(title, head, rows):
	widths = [max(len(str(r[i])) for r in [head] + rows) for i in range(len(head))]
	line = lambda r: "  " + "  ".join(str(x).ljust(w) if i == 0 else str(x).rjust(w) for i, (x, w) in enumerate(zip(r, widths)))
	return [title, line(head), "  " + "  ".join("-" * w for w in widths)] + [line(r) for r in rows] + [""]


def long_frames(streams, side=""):
	n = sum(s.get(f"frame{side}_n", 0) for s in streams if "long_frames" in s)
	return f"{100 * sum(s.get('long_frames' + side, 0) for s in streams) / n:.1f} %" if n else "-"


def price(row, other):
	"""what waiting for the game costs, launch by launch"""
	if not other or row.phase != "all waits":
		return "-"
	speed = lambda r, folder: med([s["gbps"] for s, f in zip(r.streams, r.launches) if f == folder])
	v = [100 * (1 - speed(row, f) / speed(other, f)) for f in dict.fromkeys(row.launches) if f in other.launches]
	return f"{med(v):.1f} % ({min(v):.1f} to {max(v):.1f})" if v else "-"


def load(folder):
	"""{(preset, phase): Row}, the number of launches that count, the lines about those that don't"""
	rows, good, lost = {}, 0, []
	order = list(PRESETS)
	valid = {r["id"]: r.get("valid") for r in (read_json(os.path.join(folder, "plan.json"), {}) or {}).get("runs", [])}
	for d in sorted(glob.glob(os.path.join(folder, "runs", "*", "")), key=lambda d: (read_json(d + "run.json", {}) or {}).get("started", 0)):
		if (name := os.path.basename(d[:-1])) == "unfinished":
			continue
		if not valid.get(name):
			lost.append(name)
			continue
		try:
			run, result, frames = read_json(d + "run.json"), read_json(d + "streams.json"), common.read_gz(d + "frames.json.gz")
			if not run or not result:
				raise ValueError
		except (OSError, ValueError, EOFError):
			lost.append(f"{name} (its files can't be read)")
			continue
		good += 1
		for s in result["streams"]:
			if s["counted"] and s.get("seconds"):
				rows.setdefault((run["preset"], s["phase"]), Row(run["preset"], s["phase"], run)).add(d, s, frames)
	place = lambda key: (order.index(key[0]) if key[0] in order else len(order), list(rows).index(key))
	return {k: rows[k] for k in sorted(rows, key=place)}, good, lost


def make(folder):
	rows, good, lost = load(folder)
	plan = read_json(os.path.join(folder, "plan.json"))
	out = [f"{' '.join(plan['words'])}: {good} of {len(plan['runs'])} launches are done and valid, on the {plan['pc']}"] + [f"  not valid: {x}" for x in lost]
	out += ["  " + line for line in read(os.path.join(folder, "system.txt")).splitlines()] + [""]
	if not rows:
		return
	out += [f"  {n}: {PRESETS[n]['about'] if n in PRESETS else r.run['about']}. Set {r.run['set']}, {r.run['workers']} workers" for n, r in {r.preset: r for r in rows.values()}.items()] + [""]

	# without a stream: all launches whose frames do the same, in one row
	lines, alike = [], {}
	for r in rows.values():
		if r.phase != "nothing waits" and PRESETS.get(r.preset, {}).get("phases") != "changes":
			title = "no stream" + ("" if r.run["game"] else ", no game") + (", changes over staging" if r.run["settings"]["gmc.ForceStagingUploadArenaMode"] == "true" else "")
			alike.setdefault(title, []).append(r)
	for title, mine in sorted(alike.items()):
		quiet = {k: [x for r in mine for x in r.quiet[k]] for k in KEYS}
		lines.append([title, "-", "-", "-", "-"] + [two(quiet[k]) for k in KEYS] + [long_frames([s for r in mine for s in r.streams], "_quiet")])
	for r in rows.values():
		v = [s["gbps"] for s in r.streams]
		lines.append([r.name, len(set(r.launches)), len(v), num(med(v)), f"{min(v):.2f} to {max(v):.2f}"] + [two(r.beside[k]) for k in KEYS] + [long_frames(r.streams)])
	out += table("What does a stream do to the frame and to the game? (ms)", ["preset", "launches", "streams", "GB/s", "from to", "array writes", "BAR writes", "both", "update", "frame", "over 1.5 x"], lines)

	lines = []
	for (name, phase), r in rows.items():
		other = rows.get((name, "frame waits"))
		lines.append([r.name, num(r.mid("drive_gbps")), num(r.mid("cpu_s_per_gb"), ".3f"), num(r.mid("ram_per_byte")), share(r.mid("submits_held_share")), share(r.mid("workers_held_share")), share(r.mid("wait_reads_share")),
			share(r.mid("wait_slot_share")), share(r.mid("wait_staging_share")), f"{num(r.mid('submit_us_p50'), '.0f')} / {num(r.mid('submit_us_p99'), '.0f')}" if r.mid("submit_us_p50") else "-", price(r, other)])
	out += table("What does it cost, and what does it wait for?", ["preset", "drive GB/s", "CPU s per GB", "RAM", "submits held", "workers held", "for the drive", "for a copy slot", "for staging", "one submit, us", "game's price"], lines)

	if changes := [r for r in rows.values() if PRESETS.get(r.preset, {}).get("phases") == "changes"]:
		out += table("What do the frame's own writes cost? (ms, no stream)", ["changes"] + ["array writes", "BAR writes", "both", "frame"], [[r.phase] + [two(r.quiet[k]) for k in ("array", "bar", "both", "frame")] for r in changes])

	# workers x reads
	cells = {(m[1], int(m[2]), int(m[3])): (rows[n, "nothing waits"].mid("gbps"), r.mid("gbps")) for (n, phase), r in rows.items() if phase == "all waits" and (m := re.fullmatch(r"(v\d)-w(\d+)-r(\d+)", n)) and (n, "nothing waits") in rows}
	for path in sorted({p for p, _, _ in cells}):
		reads = sorted({d for p, _, d in cells if p == path})
		lines = [[f"{w} workers"] + [f"{cells[path, w, d][0]:.2f} / {cells[path, w, d][1]:.2f}" if (path, w, d) in cells else "-" for d in reads] for w in sorted({w for p, w, _ in cells if p == path})]
		out += table(f"{path}, GB/s: nothing waits / everything waits", ["reads per worker"] + [str(d) for d in reads], lines)

	first = next(iter(rows.values())).run["schedule"]["streams"][0]["textures"]
	with open(os.path.join(folder, "summary.txt"), "w") as f:
		f.write("\n".join(out + [WORDS.format(textures=first)]) + "\n")
	table_rows = [{"preset": r.preset, "phase": r.phase, "set": r.run["set"], "launch": os.path.basename(d[:-1]), "stream": s["n"], **{k: v for k, v in s.items() if k not in ("n", "phase", "counted", "quiet", "lo", "hi", "clear")}}
		for r in rows.values() for s, d in zip(r.streams, r.launches)]
	with open(os.path.join(folder, "streams.csv"), "w", newline="") as f:
		w = csv.DictWriter(f, list(dict.fromkeys(k for r in table_rows for k in r)), restval="")
		w.writeheader()
		w.writerows(table_rows)
