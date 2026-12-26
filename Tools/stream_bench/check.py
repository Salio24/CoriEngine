"""check.py: is a launch valid? And before anything runs: does the program know every setting, and does it take the values? It moves a value outside of a setting's range to the nearest end and says nothing."""
import json, os, re

import common
from common import REPO, med, read, read_json


def known_settings():
	"""{"gmc.DecodeAhead": (type, (from, to) or None or the names of the enum)} as the engine's source declares them"""
	text = read(os.path.join(REPO, "Engine", "src", "Graphics", "RendererSettings.hpp"))
	enums = {m[1]: re.findall(r"\w+", m[2]) for m in re.finditer(r"enum class (\w+)\s*\{([^}]*)\}", text)}
	out, category, limits = {}, None, None
	for line in text.splitlines():
		if m := re.search(r's_Category\{ "(\w+)" \}', line):
			category = m[1]
		if m := re.search(r"CVar::Range\{\s*([\d.]+),\s*([\d.]+)\s*\}", line):
			limits = float(m[1]), float(m[2])
		if (m := re.match(r"\s*(bool|uint32_t|uint64_t|float|" + "|".join(enums) + r") (\w+)\{", line)) and category:
			out[f"{category}.{m[2]}"], limits = (m[1], enums.get(m[1], limits)), None
	return out


def wrong_settings(names, pc):
	"""what the engine would not take, as lines"""
	known, out = known_settings(), []
	for name in names:
		live = [line.split(" ") for _, line in common.schedule_of(name, pc)["steps"] if not line.startswith("stream.")]
		for key, value in [*common.settings_of(name, pc).items(), *live]:
			kind, allowed = known.get(key, (None, None))
			if kind is None:
				out.append(f"{name}: the program has no setting {key}")
			elif not (value in ("true", "false") if kind == "bool" else value in allowed if isinstance(allowed, list) else re.fullmatch(r"\d+(\.\d+)?", value) and (not allowed or allowed[0] <= float(value) <= allowed[1])):
				out.append(f"{name}: {key} doesn't take {value}" + (f", only {allowed[0]:g} to {allowed[1]:g}" if isinstance(allowed, tuple) else ""))
	return out


def check_run(folder):
	"""(one line about the launch, is it bad?)"""
	run, log = read_json(os.path.join(folder, "run.json"), {}), read(os.path.join(folder, "log.txt"))
	result, bad, notes = common.reduce_run(folder), [], []
	if run["state"] == "died":
		bad.append(f"the program crashed (exit {run['exit']})")
	elif run["state"] == "hung":
		bad.append("the program hung")
	if wrong := re.findall(r"CORI_STREAM_TEST step '(.*?)' (?:failed\. Error: (.*)|is not)", log):
		bad.append(f"a step failed: {wrong[0][0]}: {wrong[0][1][:150]}")
	applied = re.search(r"Applied (\d+) of (\d+) settings", log)
	if not applied or int(applied[1]) != len(run["settings"]):
		bad.append(f"{applied[1] if applied else 'none'} of {len(run['settings'])} settings were applied")
	if (m := re.search(r"TBB scheduler: .*?low arena (\d+)", log)) and int(m[1]) != run["workers"]:
		bad.append(f"the program runs with {m[1]} texture workers instead of {run['workers']}")
	if any("validation" in x for x in run.get("layers", [])):
		bad.append("the validation layer was loaded")
	if run["settings"]["rc.RenderThreadFifo"] != "0" and run.get("render_fifo") is False:
		bad.append("the render thread did not get its real-time priority (ulimit -r has to be at least 1)")
	if run["path"] == "v3" and re.search(r"host image copy will not be used", log, re.I):
		bad.insert(0, "this PC can't do host image copy, it needs resizable BAR and a driver with VK_EXT_host_image_copy. The v1 presets run without it")
	if family := re.search(r"link rate: .* on queue family (\d+)", log):
		notes.append(f"queue family {family[1]}")
		if run["path"] == "v1" and "transfer_queue" in run["env"].get("RADV_EXPERIMENTAL", "") and int(family[1]) < 2:   # 0 and 1 are graphics and compute
			bad.append("the driver didn't give the queue that only copies, so the copies ran on the compute queue. Is Mesa new enough?")
	if "will be read with pread" in log:
		bad.append("io_uring doesn't work here (sysctl kernel.io_uring_disabled)")
	# a few old assets are still PNG or JPG files, which the texture loader doesn't read any more. That is no news
	errors = [l for l in log.splitlines() if re.search(r"\] \[(error|critical) *\]", l) and not re.search(r"texture file '.*\.(png|jpg)'", l)]
	if errors:
		notes.append(f"{len(errors)} errors in the log, the first: {errors[0].rpartition('] ')[2][:200] or errors[0][-200:]}")

	streams = result["streams"]
	if not result["readable"] and run["state"] != "died":
		bad.append("Tracy's recording can't be read")
	for s in streams:
		if s["loaded"] != s["want"]:
			bad.append(f"stream {s['n']}: {s['loaded']} of {s['want']} textures arrived")
		elif s["other_path"]:
			bad.append(f"stream {s['n']}: {s['other_path']} textures took the other path")
	good = [s for s in streams if s.get("seconds")]
	if (result.get("acquire_p50") or 0) > 2:
		bad.append(f"every frame waited {result['acquire_p50']:.1f} ms for the screen. It has to refresh faster than burn.TargetFps, a lower value goes into this PC's line in PCS (presets.py)")
	if good and not any("cpu_s_per_gb" in s for s in good):
		notes.append("no CPU times")
	if run["game"] and result.get("updates_per_second") and not 58 < result["updates_per_second"] < 62:
		notes.append(f"the game was updated {result['updates_per_second']} times a second instead of 60")
	if run.get("other_programs_cores", 0) > 1:
		notes.append(f"other programs used {run['other_programs_cores']} cores")
	if c := run.get("card"):
		notes.append(f"PCIe {c['pcie.link.gen.current'][0]:.0f} x{c['pcie.link.width.current'][0]:.0f}, {c['clocks.gr'][0]:.0f} to {c['clocks.gr'][1]:.0f} MHz, {c['temperature.gpu'][1]:.0f} °C")
	name = f"{run['preset']} on {run['set']}"
	notes = f" [{'; '.join(notes)}]" if notes else ""
	if bad:
		return f"{name}: NOT VALID: {'; '.join(bad[:3])}{notes}", True
	speed = [s["gbps"] for s in good if s["counted"]]
	return f"{name}: ok, {med(speed):.2f} GB/s ({min(speed):.2f} to {max(speed):.2f}, {len(speed)} streams){notes}", False


def too_slow(folder):
	"""the textures were cleared before all of them had arrived. Nothing else went wrong, or the engine crashed over it: it can't drop a texture yet while copies into it are waiting"""
	run, streams = read_json(os.path.join(folder, "run.json"), {}), (read_json(os.path.join(folder, "streams.json"), {}) or {}).get("streams", [])
	if run.get("state") == "died":
		return "CORI_STREAM_TEST ran 'stream.clear'" in read(os.path.join(folder, "log.txt")) and re.findall(r"CORI_STREAM_TEST ran '([^']*)'", read(os.path.join(folder, "log.txt")))[-1:] in (["stream.clear"], ["stream.dropcache"])
	short = [s for s in streams if s["loaded"] != s["want"]]
	return run.get("state") == "done" and bool(short) and all(s["asked"] == s["want"] and not s["failed"] and s["loaded"] for s in short)
