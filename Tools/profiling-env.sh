#!/usr/bin/env bash
# Host setup for profiling CoriEngine with Tracy.
#
# Tracy needs three things the distro locks down by default:
#   1. perf_event_paranoid <= -1   - unprivileged system-wide perf events
#   2. readable tracefs            - it reads sched_switch/sched_waking/drm_vblank_event
#                                    tracepoint IDs before calling perf_event_open. Without
#                                    them it reports "id: -1" and silently continues with no
#                                    thread state, which looks like "context switches don't work"
#   3. rtprio                      - its sampling thread wants SCHED_FIFO; without it the thread
#                                    draining ~240 perf ringbuffers can be preempted and drop
#                                    events, which defeats the point of measuring preemption
#
# GPU clocks are deliberately not part of install/session - forcing 'high' pins max sclk and
# burns power. Lock it only while measuring, because 'auto' DPM transitions show up as
# multi-hundred-us fence waits at high frame rates.

set -euo pipefail

SYSCTL_FILE=/etc/sysctl.d/99-cori-profiling.conf
LIMITS_FILE=/etc/security/limits.d/99-cori-profiling.conf
UNIT_NAME=cori-tracefs-perms.service
UNIT_FILE=/etc/systemd/system/$UNIT_NAME
TRACEFS=/sys/kernel/tracing

# Upstream/Fedora default, restored by 'uninstall'.
DEFAULT_PARANOID=2

# Files Tracy actually reads. Readability of these is the real gate.
TRACEPOINTS=(
	"$TRACEFS/events/sched/sched_switch/id"
	"$TRACEFS/events/sched/sched_waking/id"
	"$TRACEFS/events/drm/drm_vblank_event/id"
)

usage() {
	cat <<-EOF
		usage: $(basename "$0") <command>

		  install       persistent system config; survives reboot (root)
		  uninstall     remove that config and restore defaults (root)
		  session       apply to the running kernel only, write nothing (root)
		  check         verify current state; run after a reboot
		  clocks high|auto    pin or release GPU clocks, for the duration of a measuring run (root)

		'session' covers everything that is live kernel state. The rtprio limit is not live
		state - it is applied at login from limits.d - so only 'install' can grant it.
	EOF
}

need_root() {
	if [[ $EUID -ne 0 ]]; then
		echo "error: '$1' needs root - re-run with sudo" >&2
		exit 1
	fi
}

gpu_dpm_path() {
	local p
	for p in /sys/class/drm/card*/device/power_dpm_force_performance_level; do
		[[ -f $p ]] && { echo "$p"; return 0; }
	done
	return 1
}

apply_paranoid() {
	sysctl -q -w kernel.perf_event_paranoid=-1
}

apply_tracefs_perms() {
	if [[ ! -d $TRACEFS ]]; then
		echo "  tracefs not mounted at $TRACEFS, skipping"
		return 0
	fi
	chmod 755 "$TRACEFS"
	# -R with 'X' sets +x on directories only, leaving the id files as plain readable.
	chmod -R o+rX "$TRACEFS/events/sched" "$TRACEFS/events/drm" 2>/dev/null || true
}

cmd_session() {
	need_root session
	echo "applying to the running kernel only - nothing written to /etc"
	apply_paranoid
	echo "  [ok] kernel.perf_event_paranoid = -1"
	apply_tracefs_perms
	echo "  [ok] tracefs permissions relaxed"
	echo
	echo "reverts on reboot. rtprio is granted at login, so it is unavailable in this mode;"
	echo "run 'install' if you want Tracy's sampling thread at SCHED_FIFO."
}

cmd_install() {
	need_root install
	local target_user=${SUDO_USER:-root}

	echo "installing persistent profiling config for user '$target_user'"

	printf '# Tracy needs unprivileged system-wide perf events.\nkernel.perf_event_paranoid = -1\n' > "$SYSCTL_FILE"
	sysctl -q -p "$SYSCTL_FILE"
	echo "  [ok] $SYSCTL_FILE"

	printf '# Tracy sampling thread requests SCHED_FIFO.\n%s\t-\trtprio\t99\n' "$target_user" > "$LIMITS_FILE"
	echo "  [ok] $LIMITS_FILE  (takes effect on next login)"

	# tracefs is recreated by the kernel each boot, so its permissions cannot live in a
	# static config file - they have to be reapplied by a unit.
	cat > "$UNIT_FILE" <<-'EOF'
		[Unit]
		Description=Relax tracefs permissions for Tracy profiling
		ConditionPathExists=/sys/kernel/tracing

		[Service]
		Type=oneshot
		RemainAfterExit=yes
		ExecStart=/bin/chmod 755 /sys/kernel/tracing
		ExecStart=/bin/chmod -R o+rX /sys/kernel/tracing/events/sched /sys/kernel/tracing/events/drm
		ExecStart=/bin/chmod -R o+rX /sys/kernel/tracing/events/gpu_scheduler /sys/kernel/tracing/events/dma_fence
		ExecStart=/bin/chmod -R o+rX /sys/kernel/tracing/events/amdgpu

		[Install]
		WantedBy=multi-user.target
	EOF
	systemctl daemon-reload
	systemctl enable --now "$UNIT_NAME" >/dev/null
	echo "  [ok] $UNIT_FILE  (enabled)"

	apply_tracefs_perms
	echo
	echo "done. log out and back in once so the rtprio limit applies, then run 'check'."
	echo "note: paranoid=-1 lets any local process observe system-wide scheduling."
}

cmd_uninstall() {
	need_root uninstall
	echo "removing persistent profiling config"

	if [[ -f $UNIT_FILE ]]; then
		systemctl disable --now "$UNIT_NAME" >/dev/null 2>&1 || true
		rm -f "$UNIT_FILE"
		systemctl daemon-reload
		echo "  [ok] removed $UNIT_FILE"
	else
		echo "  [--] $UNIT_FILE not present"
	fi

	for f in "$SYSCTL_FILE" "$LIMITS_FILE"; do
		if [[ -f $f ]]; then
			rm -f "$f"
			echo "  [ok] removed $f"
		else
			echo "  [--] $f not present"
		fi
	done

	sysctl -q -w "kernel.perf_event_paranoid=$DEFAULT_PARANOID"
	echo "  [ok] kernel.perf_event_paranoid = $DEFAULT_PARANOID"

	# Locking the root directory re-gates the whole tree; the kernel rebuilds tracefs with
	# stock modes on the next boot anyway.
	[[ -d $TRACEFS ]] && chmod 700 "$TRACEFS" && echo "  [ok] $TRACEFS locked to 0700"

	local p
	if p=$(gpu_dpm_path); then
		echo auto > "$p"
		echo "  [ok] gpu dpm restored to auto"
	fi

	echo
	echo "done. the rtprio limit stays granted until you log out and back in."
}

cmd_clocks() {
	need_root clocks
	local mode=${1:-}
	[[ $mode == high || $mode == auto ]] || { echo "usage: clocks high|auto" >&2; exit 1; }
	local p
	p=$(gpu_dpm_path) || { echo "error: no amdgpu DPM control found" >&2; exit 1; }
	echo "$mode" > "$p"
	echo "gpu dpm -> $mode  ($p)"
}

cmd_check() {
	local ok=0

	local paranoid
	paranoid=$(cat /proc/sys/kernel/perf_event_paranoid)
	if [[ $paranoid -le -1 ]]; then
		echo "[ok]   perf_event_paranoid = $paranoid"
	else
		echo "[FAIL] perf_event_paranoid = $paranoid (need <= -1)"; ok=1
	fi

	# Test real readability as the invoking user - the mode bits alone can lie.
	local missing=0 f
	for f in "${TRACEPOINTS[@]}"; do
		[[ -r $f ]] && head -c1 "$f" >/dev/null 2>&1 || { echo "[FAIL] unreadable: $f"; missing=1; }
	done
	if [[ $missing -eq 0 ]]; then
		echo "[ok]   tracefs tracepoint IDs readable"
	else
		echo "       -> sudo $0 session   (or 'install' to make it survive reboot)"; ok=1
	fi

	local rtprio
	rtprio=$(ulimit -Hr 2>/dev/null || echo 0)
	if [[ ${rtprio:-0} -gt 0 ]]; then
		echo "[ok]   rtprio hard limit = $rtprio"
	else
		echo "[warn] rtprio = 0; Tracy's sampling thread stays at normal priority and may drop events"
	fi

	echo -n "[info] persistent config: "
	if [[ -f $SYSCTL_FILE || -f $UNIT_FILE || -f $LIMITS_FILE ]]; then
		echo "installed"
	else
		echo "not installed (session-only or unconfigured)"
	fi

	local p
	if p=$(gpu_dpm_path); then
		echo "[info] gpu dpm = $(cat "$p")   (use 'clocks high' while measuring)"
	fi

	# TRACY_NO_EXIT is on, so any run that asserts or crashes stays alive holding the port
	# and every later run silently fails to bind it.
	if ss -tln 2>/dev/null | grep -q ':8086'; then
		echo "[warn] something is already listening on :8086 - likely a wedged run:"
		pgrep -a -f RendererSandbox | sed 's/^/         /' || true
	else
		echo "[ok]   port 8086 free"
	fi

	exit $ok
}

case "${1:-}" in
	install)   cmd_install ;;
	uninstall) cmd_uninstall ;;
	session)   cmd_session ;;
	check)     cmd_check ;;
	clocks)    shift; cmd_clocks "$@" ;;
	*)         usage; exit 1 ;;
esac
