"""presets.py: what the bench can run. BASE is the finished version of the streaming, every preset is BASE plus the few settings it names.

v1 = staging: the workers decode, copy into staging, the streaming line submits copies on the transfer queue.
v3 = host image copy: the workers decode and copy into the image themselves.
A setting is written like in the console: "gmc." and "rc." are read at the start of the program, "gms.", "load." and "burn." can change while it runs."""

DEFAULT_SET = "z2-c128w32"   # texture set: lambda 2, chunks of 128 KiB, search window of the encoder 32 KiB. Without w: the encoder's own window

# ------------------------------------------------------------------------------------------------------------------ every launch

BASE = {
	# the frame: a fixed GPU load, 4 MiB of changed data that has left the CPU's caches, in elements of 64 bytes, every second one of the 8 MiB that are walked over
	"rc.RenderThreadFifo": "1", "rc.ValidationLayers": "false",
	"burn.TargetFps": "150", "burn.Groups": "4096", "burn.Freeze": "false",
	"load.KiB": "4096", "load.Density": "50", "load.ElementBytes": "64", "load.SpanMiB": "256", "load.Shuffle": "false",
	# what waits for the frame: v1's submits for the array and the BAR writes, its memcpy for the array writes, v3's copies for the BAR writes, decoding for the array writes
	"gmc.StreamingLineSubmitHoldMode": "eDramAndPCIe", "gmc.StreamingLineCopyToStagingHoldMode": "eDram", "gmc.HostImageCopy_CopyHoldMode": "ePCIeLink",
	"gmc.DecodeHoldMode": "eDram", "gmc.IoHoldMode": "eNone",
	"gms.HoldGameUpdate": "true",   # what waits for the array writes also waits for the game's update
	# the ring: up to 3 chunks decoded ahead, copies from 2 chunks on. 2 host copies at once
	"gmc.DecodeAhead": "3", "gmc.MinHostCopyRequest": "2", "gmc.HostCopyConcurrency": "2",
	# 4 reads of 512 KiB per worker, no limit over all workers (the engine's default is 32 MiB)
	"gmc.IoUringDepth": "4", "gmc.IoUringRequestKiB": "512", "gmc.IoUringMaxInFlightKiB": "1048576", "gmc.AssetReaderDisableRing": "false", "gmc.SyncIOReadStripKiB": "8192",
	"gmc.LazyTextureReadSubmits": "false", "gmc.PauseForDRB": "false",
	"gmc.LineStagingSizeMiB": "64", "gmc.StreamingLineTargetUs": "300",   # one submit lasts 300 us at most
	"gmc.ForceStagingUploadArenaMode": "false", "gmc.TextueMemoryPoolBlockSizeMiB": "256",
}
PATHS = {"v1": {"gmc.TextureStreamingMode": "eDecodeThenStaging"}, "v3": {"gmc.TextureStreamingMode": "eHostImageCopy"}}
WORKERS = 8                                  # texture workers
ENV = {"CORI_TBB_NORMAL_WORKERS": "3"}       # threads that the simulated game may use
GAME = "stream.sim 1500 60000 3"             # bodies, entities, tasks

# What differs between our two PCs. copies: a stream loads this many copies of 25 textures, so that they fit into the card's memory. helper_cpu: where tracy-capture, the sampler and Tracy's own threads run
PCS = {
	"desktop": {"about": "Ryzen 9 3900X, RX 7900 GRE, PCIe 3 x16, drive with 3.7 GB/s", "copies": 12, "helper_cpu": 19,
		"settings": {"gmc.TextueMemoryPoolTotalSizeMiB": "6144"}, "env": {"RADV_EXPERIMENTAL": "transfer_queue"}},   # without it the driver has no queue that only copies
	"laptop": {"about": "Ryzen AI 7 350, RTX 5050 Laptop, PCIe 4 x4, drive with 7 GB/s", "copies": 12, "helper_cpu": None,
		"settings": {"gmc.TextueMemoryPoolTotalSizeMiB": "5120", "burn.TargetFps": "100"}, "env": {}},
}

# ------------------------------------------------------------------------------------------------------------ the time of a launch

# Seconds since the start of the program. The first stream only warms up. After hold seconds the textures are cleared, gap seconds later the next stream starts
GAME_AT, FIRST, HOLD, GAP, STREAMS = 3.0, 9.0, 2.0, 1.5, 12

# One launch, several kinds of streams. alternate: the kinds take turns, every second pass starts with the other one. fixed: one after the other
PHASES = {
	"game": ("alternate", [("frame waits", ["gms.HoldGameUpdate false"]), ("all waits", ["gms.HoldGameUpdate true"])]),
	# "nothing waits": the frame changes nothing and the game isn't waited for, so no hold has anything to do
	"drive": ("alternate", [("nothing waits", ["gms.HoldGameUpdate false", "load.KiB 0"]), ("all waits", ["gms.HoldGameUpdate true", "load.KiB 4096"])]),
	# from little to much by what one frame touches, because the engine's containers never shrink. Changed data in the cache first, then data that has left it
	"changes": ("fixed", [("1 MiB", ["load.KiB 1024"]), ("2 MiB", ["load.KiB 2048"]), ("4 MiB, density 100", ["load.Density 100", "load.KiB 4096"]), ("4 MiB", ["load.Density 50"]),
		("8 MiB, density 100", ["load.Density 100", "load.KiB 8192"]), ("8 MiB", ["load.Density 50"]), ("4 MiB, density 25", ["load.KiB 4096", "load.Density 25"]), ("16 MiB", ["load.Density 50", "load.KiB 16384"]),
		("8 MiB, density 25", ["load.KiB 8192", "load.Density 25"]), ("4 MiB, density 5", ["load.KiB 4096", "load.Density 5"]),
		("4 MiB, cold", ["load.Density 50", "load.ElementBytes 64", "load.SpanMiB 256"]), ("4 MiB, cold, density 25", ["load.Density 25"]), ("4 MiB, cold, shuffled", ["load.Density 50", "load.Shuffle true"])]),
}

# -------------------------------------------------------------------------------------------------------------------- the presets

PRESETS = {}


def preset(name, about, *settings, **more):
	"""more: set, workers, env, phases, game (False: no simulated game, and every frame has the same GPU work), pc (only runs there), hold, gap"""
	PRESETS[name] = {"path": name[:2], "about": about, "settings": {k: str(v) for part in settings for k, v in part.items()}, **more}


FRAME_ONLY = {"gms.HoldGameUpdate": "false"}
FREE = {"v1": {"gmc.StreamingLineSubmitHoldMode": "eNone", "gmc.StreamingLineCopyToStagingHoldMode": "eNone", "gmc.DecodeHoldMode": "eNone", **FRAME_ONLY},
	"v3": {"gmc.HostImageCopy_CopyHoldMode": "eNone", "gmc.DecodeHoldMode": "eNone", **FRAME_ONLY}}
GATE = {"gmc.StreamingLineCopyToStagingHoldMode": "eNone", "gmc.DecodeHoldMode": "eNone", **FRAME_ONLY}
NO_LIMIT = {"v1": {"gmc.StreamingLineTargetUs": 2000}, "v3": {"gmc.HostCopyConcurrency": 16}}   # the largest values the engine takes, 16 copies are more than there are workers
ring = lambda ahead, smallest: {"gmc.DecodeAhead": ahead, "gmc.MinHostCopyRequest": smallest}

# the opening of the talk
for p in PATHS:
	preset(f"{p}-whole", "like naive, but a texture is decoded completely, then copied at once", FREE[p], NO_LIMIT[p], ring(128, 128), {"gmc.LineStagingSizeMiB": 256} if p == "v1" else {})
	preset(f"{p}-naive", "built properly, but nobody schedules it: nothing waits, no limits, every chunk is copied by itself", FREE[p], NO_LIMIT[p], ring(1, 1))
	preset(f"{p}-free", "with the limits and with merged chunks, still nothing waits", FREE[p])
	preset(f"{p}-finished", "everything waits, also for the game's update")
	preset(f"{p}-wait", "finished, once without and once with waiting for the game, in turns", phases="game")
	preset(f"{p}-nogame", "without the game", FRAME_ONLY, game=False)

# staging: what has to wait
preset("v1-gate", "only the submits wait", GATE)
preset("v1-memram", "the submits wait, and the memcpy for the array writes", {"gmc.DecodeHoldMode": "eNone"}, FRAME_ONLY)
preset("v1-memonly", "only the memcpy waits, for the array writes. The submits don't", {"gmc.StreamingLineSubmitHoldMode": "eNone", "gmc.DecodeHoldMode": "eNone"}, FRAME_ONLY)

# length of one submit
for us in (100, 200, 400, 500):   # 300 is v1-finished
	preset(f"v1-submit{us}", f"finished, one submit lasts {us} us at most", {"gmc.StreamingLineTargetUs": us})
preset("v1-free-submit2000", "nothing waits, only the length of a submit differs from v1-free", FREE["v1"], {"gmc.StreamingLineTargetUs": 2000})

# the queue. Mesa only offers the queue that only copies with the variable of the desktop above; without it the engine takes the async compute queue
preset("v1-compute", "finished, but the copies run on the async compute queue", pc="desktop", env={"RADV_EXPERIMENTAL": None})
preset("v1-compute-nogame", "the same without the game", FRAME_ONLY, pc="desktop", env={"RADV_EXPERIMENTAL": None}, game=False)

# host copies at once
for n in (1, 4, 6):   # 2 is v3-wait
	preset(f"v3-copies{n}", f"{n} host cop{'y' if n == 1 else 'ies'} at once, waiting for the game in turns", {"gmc.HostCopyConcurrency": n}, phases="game", hold=3.0 if n == 1 else HOLD)

# the ring. 3 and 2 are the wait presets
for p, a, m in (("v3", 2, 1), ("v3", 2, 2), ("v3", 3, 1), ("v3", 4, 2), ("v3", 4, 4), ("v3", 16, 2), ("v3", 16, 8), ("v1", 2, 2), ("v1", 16, 8)):
	preset(f"{p}-ring{a}by{m}", f"up to {a} chunks decoded ahead, copies from {m} on", ring(a, m), phases="game")
preset("v3-c64-ring6by4", "v3-wait for textures with chunks of 64 KiB: 6 and 4 of them are as many KiB as 3 and 2 of 128", ring(6, 4), set="z2-c64w32", phases="game")

# workers and reads. A worker that waits for the frame goes on ordering reads
READ_WORKERS = (3, 4, 5, 6, 8, 10, 12)
for p in PATHS:
	for n in (4, 6, 10, 12, 16):   # 8 is the wait preset
		preset(f"{p}-workers{n}", f"{n} texture workers, waiting for the game in turns", workers=n, phases="game", hold=3.0 if n == 4 else HOLD)
	for n in READ_WORKERS:
		for reads in (2, 4, 8, 16):
			preset(f"{p}-w{n}-r{reads}", f"{n} workers with {reads} reads of 512 KiB each", {"gmc.IoUringDepth": reads}, workers=n, phases="drive", hold=3.0 if n < 6 else HOLD)

# staging memory
preset("v1-staging512", "512 MiB of staging, waiting for the game in turns", {"gmc.LineStagingSizeMiB": 512}, phases="game")
for n in (16, 32):
	preset(f"v1-gate-staging{n}", f"only the submits wait, {n} MiB of staging", GATE, {"gmc.LineStagingSizeMiB": n})

# the frame's own changes: how much, how dense, in which order. The times without a stream are the answer
preset("v1-free-steps", "no game, 13 kinds of changes, the first ten of them in the CPU's caches. The density is the share of the elements in a row that change", FREE["v1"], {"load.KiB": 1024, "load.ElementBytes": 0, "load.SpanMiB": 0}, game=False, phases="changes", gap=2.5)

# the encoder's search window
preset("v1-wait-window", "v1-wait for textures made with the encoder's own search window, 128 bytes instead of 32 KiB", set="z2-c128", phases="game")

# the frame's changes over staging instead of straight into the card's memory
preset("v1-arena-staging", "finished, but the frame's changes go through staging", {"gmc.ForceStagingUploadArenaMode": "true"})

# --------------------------------------------------------------------------------------------------------------------- the suites

both = lambda *names: [f"{p}-{n}" for n in names for p in PATHS]
SUITES = {
	"show": ("What does it cost to let the stream schedule itself?", both("whole", "naive", "free", "finished")),
	"holds": ("Staging: what has to wait, one step after the other?", ["v1-naive", "v1-free", "v1-gate", "v1-memram", "v1-wait", "v1-finished", "v1-memonly"]),
	"submits": ("How long may one submit be?", ["v1-submit100", "v1-submit200", "v1-finished", "v1-submit400", "v1-submit500", "v1-free", "v1-free-submit2000"]),
	"queue": ("What if the copies run on the async compute queue?", ["v1-finished", "v1-compute", "v1-nogame", "v1-compute-nogame"]),
	"workers": ("How many workers, and what does waiting for the game cost with them?", both("workers4", "workers6", "wait", "workers10", "workers12", "workers16")),
	"reads": ("Workers x reads: what keeps the drive busy although the stream waits?", both(*[f"w{n}-r{r}" for n in READ_WORKERS for r in (2, 4, 8, 16)])),
	"copies": ("How many host copies at once?", ["v3-copies1", "v3-wait", "v3-copies4", "v3-copies6"]),
	"ring": ("How many chunks ahead, and how small may a copy be?", ["v3-wait", "v3-ring2by1", "v3-ring2by2", "v3-ring3by1", "v3-ring4by2", "v3-ring4by4", "v3-ring16by2", "v3-ring16by8", "v3-c64-ring6by4",
		"v1-wait", "v1-ring2by2", "v1-ring16by8"]),
	"staging": ("How much staging?", ["v1-wait", "v1-staging512", "v1-gate", "v1-gate-staging16", "v1-gate-staging32"]),
	"nogame": ("CPU time, RAM traffic and frame length without the game", both("nogame")),
	"changes": ("What do the frame's own writes cost?", ["v1-free-steps"]),
	"window": ("What does the encoder's search window bring?", ["v1-wait", "v1-wait-window"]),
	"arena": ("What if the frame's changes go through staging?", ["v1-finished", "v1-arena-staging"]),
}
KEEP_TRACES = {"v1-naive": 3, "v3-naive": 3, "v1-finished": 3, "v3-finished": 3}   # so many of Tracy's recordings stay per preset, one of all others
NOT_IN_ALL = ("arena",)   # "./run.sh all" leaves these out: another way to draw, not another way to stream
