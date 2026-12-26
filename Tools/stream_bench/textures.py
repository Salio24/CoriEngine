"""textures.py: the texture sets as one archive, for ./run.sh unpack and ./run.sh pack.
The archive has every texture of a set once. On the drive a set needs real copies, so unpack writes each of them by itself. Hard links or shared blocks would let a cache answer."""
import concurrent.futures, glob, hashlib, io, os, re, shutil, subprocess, tarfile

from common import MATERIALS, SETS, TEXTURES
from launch import output_of

ARCHIVE = os.path.join(TEXTURES, "TestTextures.tar")
README = os.path.join(TEXTURES, "README.md")   # where the textures come from
FILE = re.compile(r"(z\d+-c\d+(?:w\d+)?)/(TestTex_\d\d_Albedo\.bc3\.lz4\.ctex)")


def copies():
	"""the names of a set's copies, one for each folder with jsons"""
	return sorted(os.path.basename(d) for d in glob.glob(os.path.join(TEXTURES, "TestTex_4k_*")))


def complete(name):
	return all(len(glob.glob(os.path.join(SETS, name, c, "textures", "*.ctex"))) == MATERIALS for c in copies())


def write(path, data):
	with open(path, "wb") as f:
		os.posix_fallocate(f.fileno(), 0, len(data))   # one piece on the drive
		f.write(data)
		f.flush()
		os.fsync(f.fileno())
		os.posix_fadvise(f.fileno(), 0, 0, os.POSIX_FADV_DONTNEED)


def no_btrfs_extras(folder):
	"""btrfs: no compression and no checksums for what is written into this folder from now on. Returns whether that worked"""
	if output_of("findmnt", "-no", "FSTYPE", "-T", folder).strip() != "btrfs":
		return True
	for change in ("-m", "+C"):
		subprocess.run(["chattr", change, folder], stderr=subprocess.DEVNULL)
	return "C" in output_of("lsattr", "-d", folder).split(" ")[0]


def unpack(archive, wanted, say, stop):
	"""makes the sets that are missing"""
	if not os.path.isfile(archive):
		stop(f"there is no archive {archive}. README.md says where it belongs.")
	os.makedirs(SETS, exist_ok=True)
	with tarfile.open(archive, "r:") as tar:
		sets = {}
		for m in tar:
			if m.isfile() and (n := FILE.fullmatch(m.name)):   # nothing else gets written
				sets.setdefault(n[1], {})[n[2]] = m
		sums = {name: digest for digest, name in (line.split() for line in tar.extractfile("SHA256SUMS").read().decode().splitlines())}
		if missing := [n for n in wanted if n not in sets]:
			stop(f"the archive has no set {missing[0]}, only {', '.join(sets)}.")
		for name in wanted or sets:
			if complete(name):
				say(f"{name}: is there already")
				continue
			folder, new = os.path.join(SETS, name), os.path.join(SETS, name + ".unfinished")
			if os.path.lexists(folder):
				stop(f"{folder} is there, but files are missing in it. Please delete it, then unpack again.")
			shutil.rmtree(new, ignore_errors=True)
			need = len(copies()) * sum(m.size for m in sets[name].values())
			if shutil.disk_usage(SETS).free < need + (1 << 30):
				stop(f"{name} needs {need / 1e9:.1f} GB in {SETS}.")
			os.makedirs(new)
			if not no_btrfs_extras(new):
				say(f"{name}: could not switch off the checksums of btrfs here (chattr +C). The bench runs, but every read costs more CPU time")
			for c in copies():
				os.makedirs(os.path.join(new, c, "textures"))
			with concurrent.futures.ThreadPoolExecutor(4) as pool:
				jobs = []
				for texture, m in sets[name].items():
					data = tar.extractfile(m).read()
					if hashlib.sha256(data).hexdigest() != sums.get(m.name):
						pool.shutdown(cancel_futures=True)
						stop(f"{m.name} is damaged in the archive. Please copy or download it again.")
					jobs += [pool.submit(write, os.path.join(new, c, "textures", texture), data) for c in copies()]
				for j in jobs:
					j.result()
			os.rename(new, folder)
			say(f"{name}: {len(copies())} copies of {len(sets[name])} textures, {need / 1e9:.1f} GB")


def pack(archive, names, say, stop):
	"""makes the archive out of the first copy of each set. No names or times of this PC get into it"""
	names = names or sorted(n for n in (os.listdir(SETS) if os.path.isdir(SETS) else []) if complete(n))
	if missing := [n for n in names if not complete(n)]:
		stop(f"the set {missing[0]} is missing or not complete in {SETS}.")
	if not names:
		stop(f"there is no complete set in {SETS}.")
	if os.path.exists(archive):
		try:
			with tarfile.open(archive, "r:") as old:
				lost = sorted({m[1] for n in old.getnames() if (m := FILE.fullmatch(n))} - set(names))
		except tarfile.TarError:
			lost = []
		if lost:
			stop(f"{archive} also has {', '.join(lost)}, that would be gone. Unpack first, or give another name: ./run.sh pack other.tar")
	files = {f"{n}/{os.path.basename(p)}": p for n in names for p in sorted(glob.glob(os.path.join(SETS, n, copies()[0], "textures", "*.ctex")))}
	if wrong := [n for n in files if not FILE.fullmatch(n)]:
		stop(f"unpack would not take the name {wrong[0]}.")
	load = lambda path: open(path, "rb").read()
	with tarfile.open(archive + ".new", "w", format=tarfile.USTAR_FORMAT) as tar:
		def add(name, data):
			info = tarfile.TarInfo(name)
			info.size = len(data)
			tar.addfile(info, io.BytesIO(data))
		add("README.md", load(README))
		add("SHA256SUMS", "".join(f"{hashlib.sha256(load(p)).hexdigest()}  {n}\n" for n, p in files.items()).encode())
		for n, p in files.items():
			add(n, load(p))
	os.replace(archive + ".new", archive)
	say(f"{archive}: {', '.join(names)}, {os.path.getsize(archive) / 1e6:.0f} MB")
