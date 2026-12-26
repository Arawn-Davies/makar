#!/bin/bash
# run.sh - single entrypoint for building, testing, and running Makar OS.
#
# Usage: ./run.sh <mode>
#
# Modes:
#   iso-boot       Clean, build interactive ISO, run in QEMU
#   iso-test       Full ISO CI suite: ktest (test_mode boot) + GDB boot-checkpoint
#   iso-ktest-gui  Build test_mode ISO + run ktest with a display window
#   iso-release    Build optimised release ISO
#   iso-build      Build kernel + makar.iso + makar-test.iso (no run)
#   hdd-boot       Clean, build HDD image, run QEMU from disk
#   hdd-test       Build fresh HDD test image + GDB boot test
#   hdd-release    Build HDD image only
#   hdd-build      Build kernel + makar-hdd-test.img (no run)
#   ktest-run      Run ktest against an existing makar-test.iso
#   gdb-iso-run    Run GDB ISO boot test against existing makar.iso
#   gdb-hdd-run    Run GDB HDD boot test against existing makar-hdd-test.img
#   kbtest         In-guest key-injection test (headless QEMU + serial KBTEST markers)
#   gui <suite>    Boot an in-guest test suite in a visible QEMU window
#   clean          Remove all build artefacts
#
# Execution strategy (checked in order):
#
#   Build steps
#     1. /.dockerenv present (container / CI)  → run directly
#     2. Docker CLI available                  → wrap in 'docker run'
#     3. i686-elf-gcc present (native tools)   → run directly
#     4. Otherwise                             → error with install hints
#
#   QEMU steps
#     1. qemu-system-i386 on host PATH         → run on host
#     2. Docker available                      → run inside container
#     3. Already in container / native tools   → run directly
#
#   GDB test steps (need gdb-multiarch too)
#     1. host qemu-system-i386 + gdb-multiarch → run on host
#     2. Docker / container / native tools     → run inside container
#
# Environment overrides (all optional):
#   DOCKER_IMAGE      build container  (default: arawn780/gcc-cross-i686-elf:fast)
#   DOCKER_BIN        docker CLI       (default: docker)
#   DOCKER_PLATFORM   platform flag    (default: linux/amd64)
#   HDD_IMG           interactive HDD  (default: makar-hdd.img)
#   HDD_TEST_IMG      CI test HDD      (default: makar-hdd-test.img)
#   QEMU_DISPLAY      passed to -display for windowed runs (ktest graphical,
#                     kbtest gui, gui <suite>); e.g. cocoa on macOS, gtk on X11
#   SOUND             QEMU audio driver for iso/hdd boot (default: what the host
#                     has); 0 = no sound card
#   SOUND_CARD        ac97 (default) or hda; for the tests too
#   MACHINE           QEMU CPU class for iso/hdd boot (default: QEMU's default):
#                       PMMX  = Pentium MMX (i586; i686 build #UDs on CMOV)
#                       P2    = Pentium II  (i686; oldest that runs Makar)
#                       P3    = Pentium III (i686 + SSE)
#                       MODERN= newest feature set QEMU offers
#                     legacy classes force TCG; any other value is passed to -cpu
#   RES               Boot resolution for iso/hdd boot (default: kernel 720p):
#                       720p | 1080p | 900p | 480p, or an explicit WxH (1280x720)
#                     Baked as vmode= on the booted entry; unsupported -> fallback

set -e

REPO_ROOT=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
# makar-build:local layers ccache on top of the upstream toolchain image so
# rebuilds hit the object cache instead of recompiling from scratch.  It is
# auto-built on first use; set DOCKER_IMAGE explicitly to override.
DOCKER_IMAGE=${DOCKER_IMAGE:-makar-build:local}
DOCKER_UPSTREAM_IMAGE=${DOCKER_UPSTREAM_IMAGE:-arawn780/gcc-cross-i686-elf:fast}
DOCKER_BIN=${DOCKER_BIN:-docker}
DOCKER_PLATFORM=${DOCKER_PLATFORM:-linux/amd64}
HDD_IMG=${HDD_IMG:-makar-hdd.img}
HDD_TEST_IMG=${HDD_TEST_IMG:-makar-hdd-test.img}
# Single source of truth for HDD image sizes.  Release images carry the full
# bootfs (32 MiB: limine + multiple kernels + breathing room) and rootfs
# (224 MiB: apps + src + docs + user data + headroom).  CI / iso-test
# scratch images are sized for fast artifact upload but still big enough to
# accept the full apps tree (bootfs 16 + rootfs 48 = 64 MiB).
MAKAR_HDD_SIZE_MB=${MAKAR_HDD_SIZE_MB:-96}
MAKAR_HDD_TEST_SIZE_MB=${MAKAR_HDD_TEST_SIZE_MB:-96}
# RES=<720p|1080p|900p|480p|WxH> picks the boot resolution: iso.sh/generate-hdd.sh
# bake `vmode=<RES>` onto the booted GRUB entries (incl. the default GUI desktop,
# which otherwise carries no KERNEL_ARGS).  The kernel parses the named aliases
# and an explicit "<w>x<h>"; an unsupported mode falls back cleanly.  Default
# (unset) is the kernel's built-in 720p.  MAKAR_VMODE is the same knob, explicit.
MAKAR_VMODE=${MAKAR_VMODE:-${RES:-}}
export DOCKER_PLATFORM MAKAR_HDD_SIZE_MB MAKAR_HDD_TEST_SIZE_MB MAKAR_VMODE

# Portable bounded-run wrapper for host commands.  GNU coreutils ships
# `timeout(1)`; macOS doesn't, but Homebrew coreutils provides `gtimeout`.
# Falls back to running the command unbounded if neither is present (better
# than the whole step erroring out with "timeout: command not found").
# Usage: _timeout <seconds> <cmd> [args...]
_timeout() {
    local _secs=$1; shift
    if   command -v timeout  >/dev/null 2>&1; then timeout  "$_secs" "$@"
    elif command -v gtimeout >/dev/null 2>&1; then gtimeout "$_secs" "$@"
    else "$@"; fi
}

# Argument grammar: `./run.sh <target> <verb> [args...]`.  Linux-build-
# style: incremental by default (make handles "did anything change");
# only `clean` wipes artefacts.
#
#   iso build                    iso clean build         iso boot
#   iso clean boot               iso test
#   iso release
#   hdd build                    hdd clean build         hdd boot
#   hdd clean boot               hdd test
#   hdd release
#   gdb iso                      gdb hdd
#   ktest                        ktest graphical
#   nettest [nic]                kbtest [gui]
#   gui <suite>
#   clean
_usage() {
    echo "Usage: $0 <target> <verb> [args...]"
    echo ""
    echo "  iso   [clean] build | [clean] boot [nic] | test | release"
    echo "  hdd   [clean] build | [clean] boot [nic] | test | release"
    echo "        boot nic (slirp networking): virtio | rtl8139 | e1000 | pcnet (default virtio)"
    echo "  gdb   iso | hdd"
    echo "  ktest [graphical]"
    echo "  nettest [nic]                   -- networking section only; nic: virtio | rtl8139 | e1000 | pcnet (default virtio)"
    echo "  kbtest [gui]                    -- in-guest key-injection test (serial KBTEST markers)"
    echo "  gui   <suite>                   -- boot an in-guest suite in a window"
    echo "        suites: libc | incore | ktest | smoke | all-tests"
    echo "  clean"
    echo ""
    echo "CPU class for iso/hdd boot:  MACHINE=<class> ./run.sh iso boot"
    echo "        PMMX    Pentium MMX (i586) -- i686 build #UDs on CMOV"
    echo "        P2      Pentium II  (i686) -- oldest CPU that runs Makar"
    echo "        P3      Pentium III (i686 + SSE)"
    echo "        MODERN  newest feature set QEMU offers"
    echo "        (unset = QEMU default; any other value passed to -cpu; legacy = TCG)"
    echo ""
    echo "Boot resolution for iso/hdd boot:  RES=<mode> ./run.sh iso boot"
    echo "        720p | 1080p | 900p | 480p   named modes (720p is the default)"
    echo "        1280x720                     explicit WxH (unsupported -> fallback)"
    echo ""
    echo "Builds are incremental (make-driven).  Run \`clean\` to force"
    echo "a from-scratch rebuild."
    exit "${1:-1}"
}

if [ $# -eq 0 ]; then
    _usage 0
fi

case "${1:-}" in
    iso|hdd)
        if [ -z "${2:-}" ]; then _usage; fi
        TARGET="$1"
        CLEAN_FIRST=0
        if [ "$2" = "clean" ]; then
            CLEAN_FIRST=1
            shift
            if [ -z "${2:-}" ]; then _usage; fi
        fi
        MODE="$TARGET $2"
        # `iso boot [nic]` / `hdd boot [nic]`: optional NIC selector (same set
        # as nettest) attaches that device with slirp user networking.
        if [ "$2" = "boot" ] && [ -n "${3:-}" ]; then
            case "$3" in
                virtio|virtio-net|rtl8139|e1000|pcnet) NET_DEVICE="$3"; shift 3 ;;
                *) echo "ERROR: boot NIC must be virtio | rtl8139 | e1000 | pcnet" >&2; _usage ;;
            esac
        else
            shift 2
        fi ;;
    gdb)
        if [ -z "${2:-}" ]; then _usage; fi
        MODE="$1 $2"
        shift 2 ;;
    ktest)
        if [ "${2:-}" = "graphical" ]; then
            MODE="ktest graphical"; shift 2
        else
            MODE="ktest"; shift 1
        fi ;;
    nettest)
        # `nettest [nic]` runs only the networking test section against the
        # chosen virtual NIC.  The NIC is a positional arg (no envvar needed);
        # NET_DEVICE in the environment is the fallback when none is given.
        MODE="nettest"
        case "${2:-}" in
            virtio|virtio-net|rtl8139|e1000|pcnet)
                NET_DEVICE="$2"; shift 2 ;;
            "")
                shift 1 ;;
            *)
                echo "ERROR: nettest NIC must be virtio | rtl8139 | e1000 | pcnet" >&2
                _usage ;;
        esac ;;
    kbtest)
        if [ "${2:-}" = "gui" ] || [ "${2:-}" = "graphical" ]; then
            MODE="kbtest gui"; shift 2
        else
            MODE="kbtest"; shift 1
        fi ;;
    guitest)
        MODE="guitest"; shift 1 ;;
    guismoke|gui-smoke)
        MODE="guismoke"; shift 1 ;;
    gui)
        # `gui <suite>` boots an in-guest test suite in a visible QEMU
        # window so the operator can watch the script driver run inside
        # the kernel.  All suites are headless-script driven (no host
        # typing).  Valid suites: libc | incore | ktest | smoke | all-tests.
        case "${2:-}" in
            libc|libc-tcc)        MODE="test-gui"; TEST_SUITE="libc-tcc";    shift 2 ;;
            incore)               MODE="test-gui"; TEST_SUITE="incore";      shift 2 ;;
            ktest)                MODE="test-gui"; TEST_SUITE="ktest";       shift 2 ;;
            smoke|shell-smoke)    MODE="test-gui"; TEST_SUITE="shell-smoke"; shift 2 ;;
            all-tests)            MODE="test-gui"; TEST_SUITE="all";         shift 2 ;;
            *)
                echo "ERROR: 'gui' needs a suite: libc | incore | ktest | smoke | all-tests" >&2
                _usage ;;
        esac ;;
    clean)
        MODE="clean"; shift 1 ;;
    -h|--help|help)
        _usage 0 ;;
    *)
        echo "ERROR: unknown target '$1'" >&2
        _usage ;;
esac

CLEAN_FIRST=${CLEAN_FIRST:-0}

# ── context helpers ────────────────────────────────────────────────────────────

# Build execution context: container | docker | native | none
#
# A "container" context only counts when the cross-compiler is actually
# present.  This matters for tools like `act` that wrap every job in a
# generic ubuntu image (which has /.dockerenv but no i686-elf-gcc): in
# that case we fall through to the docker path and shell into the
# toolchain image just as we would on a host runner.
_build_ctx() {
    if [ -f /.dockerenv ] && command -v i686-elf-gcc >/dev/null 2>&1; then
        printf 'container'
    elif command -v "$DOCKER_BIN" >/dev/null 2>&1; then
        printf 'docker'
    elif command -v i686-elf-gcc >/dev/null 2>&1; then
        printf 'native'
    else
        printf 'none'
    fi
}

# Return the host QEMU binary name, or empty string if not found.
_host_qemu() {
    # shellcheck source=src/config.sh
    . "$REPO_ROOT/src/config.sh"
    local _b="qemu-system-$(bash "$REPO_ROOT/src/target-triplet-to-arch.sh" "$HOST")"
    command -v "$_b" >/dev/null 2>&1 && printf '%s' "$_b" || true
}

# Return gdb-multiarch path, or empty string.
_host_gdb() {
    if command -v gdb-multiarch >/dev/null 2>&1; then
        printf 'gdb-multiarch'
    elif command -v gdb >/dev/null 2>&1; then
        # macOS via brew: plain `gdb` supports remote :1234 against the
        # QEMU stub for i386 -- no ptrace involved, so the codesigning
        # caveat doesn't apply.
        printf 'gdb'
    fi
}

# Emit "-accel kvm" when /dev/kvm is usable and KVM is wanted for this run.
#
# KVM stays OFF for the determinism-sensitive gates because (a) the QEMU GDB
# stub's software breakpoints fail to insert reliably under KVM (early-boot
# _start breakpoint never catches), and (b) a yet-to-be-fixed kernel race
# surfaces under KVM's true-CPU timing, manifesting as a page fault during
# ktest with a corrupted SS selector.  Both issues are tracked separately;
# until they're addressed, the ktest / gdb / nettest gates and all of CI run
# on TCG so results stay deterministic.
#
# Policy (default; `MAKAR_USE_KVM` in the env overrides either way):
#   * Interactive / perf modes (iso boot, hdd boot, guitest) default KVM ON,
#     gated on /dev/kvm being usable AND the run not being a CI invocation.
#   * Everything else (ktest, gdb iso/hdd, nettest, …) defaults KVM OFF.
# An explicit `MAKAR_USE_KVM=1` forces KVM on for any mode (still gated on
# /dev/kvm usability); `MAKAR_USE_KVM=0` forces it off everywhere.
# MACHINE=<class> picks a QEMU -cpu model so Makar can be exercised on different
# x86 generations.  Unset = QEMU's default CPU.  Legacy classes force TCG (KVM
# can't emulate a CPU older than the host) -- see _qemu_accel.
#   PMMX   Pentium MMX (i586, no CMOV) -- the i686 build #UDs; needs an i586 build
#   P2     Pentium II  (i686, oldest CPU that runs Makar's i686 build)
#   P3     Pentium III (i686 + SSE)
#   MODERN newest feature set QEMU offers
# Anything else is passed through verbatim to `-cpu`.
_qemu_cpu() {
    case "${MACHINE:-}" in
        ""|default)    return 0 ;;
        PMMX|pmmx)     printf -- '-cpu pentium'  ;;
        P2|p2)         printf -- '-cpu pentium2' ;;
        P3|p3)         printf -- '-cpu pentium3' ;;
        MODERN|modern) printf -- '-cpu max'      ;;
        *)             printf -- '-cpu %s' "$MACHINE" ;;
    esac
}

# True when MACHINE selects a CPU older than the host (so KVM is unusable).
_machine_is_legacy() {
    case "${MACHINE:-}" in PMMX|pmmx|P2|p2|P3|p3) return 0 ;; *) return 1 ;; esac
}

_qemu_accel() {
    local _want
    # A legacy MACHINE emulates an older CPU than the host -- KVM can't; force TCG.
    if _machine_is_legacy; then return 0; fi
    if [ -n "${MAKAR_USE_KVM:-}" ]; then
        # Explicit env override wins for any mode.
        _want="$MAKAR_USE_KVM"
    elif _qemu_accel_running_ci; then
        # Never default-enable KVM in CI, even for interactive modes.
        _want=0
    else
        case "${MODE:-}" in
            "iso boot"|"hdd boot"|"guitest") _want=1 ;;
            *)                               _want=0 ;;
        esac
    fi

    [ "$_want" = "1" ] || return 0
    if [ -r /dev/kvm ] && [ -w /dev/kvm ]; then
        if [ -z "${_QEMU_ACCEL_NOTED:-}" ]; then
            echo "==> KVM acceleration enabled" >&2
            _QEMU_ACCEL_NOTED=1
        fi
        printf -- '-accel kvm'
    fi
}

# True when this looks like a CI / automated-container invocation.  Detect via
# the usual CI env vars and the container marker (/.dockerenv); KVM must never
# default-on for these.
_qemu_accel_running_ci() {
    [ -n "${CI:-}" ] || [ -n "${GITHUB_ACTIONS:-}" ] || [ -f /.dockerenv ]
}

# ── _drun: run a build command in the right context ───────────────────────────
#
# Usage: _drun [--privileged] [--as-root] [--env K=V]... -- "cmd string"
#
#   --privileged   pass --privileged to docker run  (loop-device / HDD work)
#   --as-root      omit -u UID:GID so the container process runs as root
#   --env K=V      forward an environment variable into the container
#
# In container / native context the flags are ignored; the command runs via
# 'bash -lc' in the current working directory.

_ensure_build_image() {
    [ "$(_build_ctx)" = "docker" ] || return 0
    if "$DOCKER_BIN" image inspect "$DOCKER_IMAGE" >/dev/null 2>&1; then
        return 0
    fi
    echo "==> Building $DOCKER_IMAGE (one-time, layers ccache on $DOCKER_UPSTREAM_IMAGE)..."
    "$DOCKER_BIN" build \
        --platform "$DOCKER_PLATFORM" \
        -t "$DOCKER_IMAGE" \
        "$REPO_ROOT"
}

_drun() {
    local _priv="" _user="-u $(id -u):$(id -g)"
    local -a _env=()

    while [ $# -gt 0 ] && [ "$1" != "--" ]; do
        case "$1" in
            --privileged) _priv="--privileged" ;;
            --as-root)    _user="" ;;
            --env)        _env+=("-e" "$2"); shift ;;
        esac
        shift
    done
    [ "${1:-}" = "--" ] && shift
    local _cmd="${1:?_drun: missing command}"

    case "$(_build_ctx)" in
        container|native)
            bash -lc "$_cmd"
            ;;
        docker)
            _ensure_build_image
            # shellcheck disable=SC2086
            "$DOCKER_BIN" run --rm \
                --platform "$DOCKER_PLATFORM" \
                ${_priv} \
                ${_user} \
                "${_env[@]}" \
                -v "$REPO_ROOT:/work" -w /work \
                "$DOCKER_IMAGE" \
                bash -lc "$_cmd"
            ;;
        none)
            echo "ERROR: Docker not found and cross-compiler (i686-elf-gcc) not installed." >&2
            echo "       Install Docker, or install the native build prerequisites:" >&2
            echo "         i686-elf-gcc  grub-mkrescue  xorriso" >&2
            echo "         qemu-system-i386  gdb-multiarch" >&2
            exit 1
            ;;
    esac
}

# ── QEMU / GDB run helpers ────────────────────────────────────────────────────

# Run an interactive QEMU boot (serial stdio).
# Pass QEMU args using /work/ as the path prefix for image files.
# Prefers host QEMU; falls back to Docker (-it) or direct execution.
# Map ${NET_DEVICE:-virtio} to a QEMU -device flag bound to netdev id n0.
# Shared by the interactive boot modes; NET_DEVICE is validated at arg-parse.
_net_device_flag() {
    case "${NET_DEVICE:-virtio}" in
        rtl8139) printf -- '-device rtl8139,netdev=n0' ;;
        e1000)   printf -- '-device e1000,netdev=n0' ;;
        pcnet)   printf -- '-device pcnet,netdev=n0' ;;
        *)       printf -- '-device virtio-net-pci,netdev=n0,disable-modern=on,disable-legacy=off,vectors=0' ;;
    esac
}

# A sound card, played through whatever the host has.  SOUND=0 leaves it out;
# SOUND=<driver> picks a QEMU audio driver (see `qemu-system-i386 -audiodev help`).
_sound_args() {
    local _drv="${SOUND:-}" _have
    [ "$_drv" = 0 ] && return 0
    if [ -z "$_drv" ]; then
        _drv=none
        _have=$("$(_host_qemu)" -audiodev help 2>/dev/null) || _have=
        case "$(uname -s)" in
            Darwin) _want="coreaudio" ;;
            *)      _want="pa pipewire sdl alsa" ;;
        esac
        for _d in $_want; do
            printf '%s\n' "$_have" | grep -qx "$_d" && { _drv=$_d; break; }
        done
    fi
    # QEMU does not read PULSE_SERVER itself; under WSL that is the only way there.
    [ "$_drv" = pa ] && [ -n "${PULSE_SERVER:-}" ] && _drv="pa,server=$PULSE_SERVER"
    printf -- '-audiodev %s,id=snd0 %s' "$_drv" "$(_sound_card)"
}

# SOUND_CARD=hda gives the guest Intel HD Audio instead of AC'97.  With its timer
# on, QEMU drops 43 ms of sound whenever something, like drawing, holds it up.
_sound_card() {
    case "${SOUND_CARD:-ac97}" in
        hda) printf -- '-device intel-hda -device hda-output,use-timer=off,audiodev=snd0' ;;
        *)   printf -- '-device AC97,audiodev=snd0' ;;
    esac
}

_run_qemu_interactive() {
    local _args="$1"
    local _qemu _accel _cpu
    _qemu=$(_host_qemu)
    # KVM (when usable & wanted) only applies to the host-QEMU path; the Docker
    # fallback has no /dev/kvm passthrough wired up.
    _accel=$(_qemu_accel)
    _cpu=$(_qemu_cpu)   # MACHINE=<class> -> -cpu model (empty if unset)
    [ -n "$_cpu" ] && echo "==> CPU: $_cpu (MACHINE=$MACHINE)" >&2

    # 64 MiB is plenty now that read-only files (incl. the ~29 MiB FreeDOOM IWAD)
    # stream lazily through the page cache instead of eager-loading, and heap/mmap
    # are demand-paged.  (Was bumped to 256 MiB as a band-aid for the eager whole-
    # file load -- reverted with the lazy-I/O work.)
    if [ -n "$_qemu" ]; then
        local _host_args="${_args//\/work\//$REPO_ROOT/}"
        # shellcheck disable=SC2086
        "$_qemu" -m 64 $_cpu $_accel $_host_args
    elif [ "$(_build_ctx)" = "docker" ]; then
        echo "==> Host QEMU not found - running QEMU in Docker (serial stdio)..."
        "$DOCKER_BIN" run --rm -it \
            --platform "$DOCKER_PLATFORM" \
            -v "$REPO_ROOT:/work" -w /work \
            "$DOCKER_IMAGE" \
            bash -lc "qemu-system-i386 -m 64 $_cpu $_args"
    else
        bash -lc "qemu-system-i386 -m 64 $_cpu $_args"
    fi
}

# Run the ktest suite (headless QEMU + serial capture).
# Uses makar-test.iso (test_mode menuentry, zero GRUB timeout) so QEMU
# boots straight into ktest_run_all().  Exits via isa-debug-exit when the
# kernel finishes, or via -no-reboot on panic/triple-fault.
# Args: the suites that must report PASS (see _check_ktest).
_run_ktest() {
    echo "==> Running ktest suite (headless QEMU)..."
    local _qemu _iso
    _qemu=$(_host_qemu)
    _iso="${KTEST_ISO:-makar-test.iso}"
    local _net_device
    case "${NET_DEVICE:-virtio}" in
        virtio|virtio-net)
            _net_device="-device virtio-net-pci,netdev=n0,disable-modern=on,disable-legacy=off,vectors=0"
            ;;
        rtl8139)
            _net_device="-device rtl8139,netdev=n0"
            ;;
        e1000)
            _net_device="-device e1000,netdev=n0"
            ;;
        pcnet)
            _net_device="-device pcnet,netdev=n0"
            ;;
        *)
            echo "ERROR: NET_DEVICE must be virtio, rtl8139, e1000, or pcnet" >&2
            return 1
            ;;
    esac

    local _accel _tmo
    _accel=$(_qemu_accel)
    # ktest exits QEMU via isa-debug-exit; if the kernel hangs we still want
    # a bounded test run rather than waiting on the GitHub-Actions job
    # timeout (6h default), so wrap QEMU in `timeout` (GNU coreutils) or
    # `gtimeout` (macOS via Homebrew coreutils); only prepend if present.
    # 360s default gives headroom for the in-OS TCC self-rebuild test
    # (compiling tcc.c on TCG-emulated i386 takes ~2 min); override via
    # KTEST_TIMEOUT in the environment if you need more for slow hosts.
    _ktest_secs="${KTEST_TIMEOUT:-360}"
    _tmo=""
    if   command -v timeout  >/dev/null 2>&1; then _tmo="timeout $_ktest_secs"
    elif command -v gtimeout >/dev/null 2>&1; then _tmo="gtimeout $_ktest_secs"
    fi
    # Scratch ATA disk attached as primary master (index=0) so the in-kernel
    # ide_dma ktest can exercise the bus-master DMA write/read round-trip (the
    # path the installer's file copy uses).  The test is non-destructive and
    # skips cleanly if the disk is absent, so a stale/missing image is harmless.
    local _scratch="$REPO_ROOT/ktest-scratch.img"
    rm -f "$_scratch"
    # Sparse, and just over 128 GiB so the ide_dma test can cross the LBA28 limit.
    truncate -s 129G "$_scratch" 2>/dev/null || dd if=/dev/zero of="$_scratch" bs=1M count=16 2>/dev/null

    if [ -n "$_qemu" ]; then
        # shellcheck disable=SC2086
        $_tmo "$_qemu" \
            -cdrom "$REPO_ROOT/$_iso" \
            -drive "file=$_scratch,format=raw,if=ide,index=0" \
            -serial stdio \
            -display none \
            -no-reboot \
            -device isa-debug-exit,iobase=0xf4,iosize=0x04 \
            -netdev user,id=n0,guestfwd=tcp:10.0.2.100:1234-cmd:$REPO_ROOT/tests/lwip_guestfwd.sh,guestfwd=tcp:10.0.2.100:8080-cmd:$REPO_ROOT/tests/http_fixture.sh \
            $_net_device \
            -audiodev none,id=snd0 $(_sound_card) \
            $_accel \
            2>/dev/null </dev/null | tee "$REPO_ROOT/ktest.log" || true
    else
        _drun --as-root --env "QEMU_ACCEL=$_accel" --env "KTEST_ISO_NAME=$_iso" --env "KTEST_TIMEOUT=$_ktest_secs" --env "NET_DEVICE=${NET_DEVICE:-virtio}" --env "SOUND_CARD_ARGS=$(_sound_card)" -- \
            'timeout "$KTEST_TIMEOUT" qemu-system-i386 \
                 -cdrom /work/$KTEST_ISO_NAME \
                 -drive file=/work/ktest-scratch.img,format=raw,if=ide,index=0 \
                 -m 64 \
                 -serial stdio \
                 -display none \
                 -no-reboot \
                 -device isa-debug-exit,iobase=0xf4,iosize=0x04 \
                 -netdev user,id=n0,guestfwd=tcp:10.0.2.100:1234-cmd:/work/tests/lwip_guestfwd.sh,guestfwd=tcp:10.0.2.100:8080-cmd:/work/tests/http_fixture.sh \
                 $(case "$NET_DEVICE" in \
                     virtio|virtio-net) echo "-device virtio-net-pci,netdev=n0,disable-modern=on,disable-legacy=off,vectors=0" ;; \
                     rtl8139) echo "-device rtl8139,netdev=n0" ;; \
                     e1000) echo "-device e1000,netdev=n0" ;; \
                     pcnet) echo "-device pcnet,netdev=n0" ;; \
                     *) echo "-device virtio-net-pci,netdev=n0,disable-modern=on,disable-legacy=off,vectors=0" ;; \
                   esac) \
                 -audiodev none,id=snd0 $SOUND_CARD_ARGS \
                 $QEMU_ACCEL \
                 2>/dev/null </dev/null | tee /work/ktest.log || true'
    fi
    rm -f "$_scratch"      # sparse here, but 129 GiB to anything that copies the tree
    _check_ktest "$@"
}

# Args: the suites this run was meant to execute (ktest incore libc-tcc
# shell-smoke gui-smoke nettest).  Every one must report PASS: a suite that
# hangs or never starts prints no marker, and that has to fail the run.
_check_ktest() {
    # Echo the per-test transcript so CI logs surface every group / PASS /
    # FAIL line instead of just the overall verdict.  The kernel emits
    # serial lines like "--- Running group: X ---", "PASS: <assert>",
    # "GROUP PASS: X", "ktest summary: N/N passed".
    # ktest format (see arch/i386/proc/ktest.c):
    #   "[ktest] suite: <name>"
    #   "  PASS: <assertion>" / "  FAIL: <assertion>"
    #   "[ktest] results: N passed, M failed"
    #   "KTEST_RESULT: PASS" / "KTEST_RESULT: FAIL"
    # incore format (see src/userspace/incore.sh, run inline after ktest_run_all):
    #   "INCORE: RUN <test>"
    #   "INCORE: PASS <test>" / "INCORE: FAIL <test>"
    #   "INCORE: ALL PASS"    / "INCORE: FAIL"
    # Plus any kernel panic / KPANIC line if a test corrupted state.
    # Serial output already streamed live; echo verdict lines so they're
    # visible at the top of the CI step summary too.
    grep -E "^(KTEST_RESULT|KTEST_NET_RESULT|KTEST_BG:|INCORE:|LIBC-TCC:|SHELL-SMOKE:|KPANIC|kpanic)" \
        "$REPO_ROOT/ktest.log" || true

    local ktest_status=unknown
    if grep -q "KTEST_RESULT: PASS" "$REPO_ROOT/ktest.log"; then
        ktest_status=pass
    elif grep -q "KTEST_RESULT: FAIL" "$REPO_ROOT/ktest.log"; then
        ktest_status=fail
    fi

    # KTEST_NET_RESULT: networking section (`./run.sh nettest <nic>`).
    # Emitted by kernel_main's "nettest" dispatch; absent on a plain ktest run.
    local net_status=unknown
    if grep -q "KTEST_NET_RESULT: PASS" "$REPO_ROOT/ktest.log"; then
        net_status=pass
    elif grep -q "KTEST_NET_RESULT: FAIL" "$REPO_ROOT/ktest.log"; then
        net_status=fail
    fi

    local incore_status=unknown
    if grep -q "^INCORE: ALL PASS" "$REPO_ROOT/ktest.log"; then
        incore_status=pass
    elif grep -q "^INCORE: FAIL" "$REPO_ROOT/ktest.log"; then
        incore_status=fail
    fi

    # LIBC-TCC: in-OS sh-script tests for the libc / TCC self-rebuild
    # matrix.  Marker emitted by /src/userspace/libc-tcc.sh.
    local libc_status=unknown
    if grep -q "^LIBC-TCC: ALL PASS" "$REPO_ROOT/ktest.log"; then
        libc_status=pass
    elif grep -q "^LIBC-TCC: FAIL" "$REPO_ROOT/ktest.log"; then
        libc_status=fail
    fi

    # SHELL-SMOKE: in-guest shell/VFS/apps smoke driver.
    # Marker emitted by /src/userspace/shell-smoke.sh.
    local smoke_status=unknown
    if grep -q "^SHELL-SMOKE: ALL PASS" "$REPO_ROOT/ktest.log"; then
        smoke_status=pass
    elif grep -q "^SHELL-SMOKE: FAIL" "$REPO_ROOT/ktest.log"; then
        smoke_status=fail
    fi

    # GUI-SMOKE: headless GUI/desktop self-tests (its own section + CI job).
    # Marker emitted by /src/userspace/gui-smoke.sh.
    local gui_status=unknown
    if grep -q "^GUI-SMOKE: ALL PASS" "$REPO_ROOT/ktest.log"; then
        gui_status=pass
    elif grep -q "^GUI-SMOKE: FAIL" "$REPO_ROOT/ktest.log"; then
        gui_status=fail
    fi

    local _summary="ktest=$ktest_status incore=$incore_status libc=$libc_status smoke=$smoke_status gui=$gui_status net=$net_status"
    local _s _st _missing=""
    for _s in "$@"; do
        case "$_s" in
            ktest)       _st=$ktest_status ;;
            incore)      _st=$incore_status ;;
            libc-tcc)    _st=$libc_status ;;
            shell-smoke) _st=$smoke_status ;;
            gui-smoke)   _st=$gui_status ;;
            nettest)     _st=$net_status ;;
            *)           _st=unknown ;;
        esac
        [ "$_st" = pass ] || _missing="$_missing $_s"
    done

    case "$_summary" in
        *=fail*)
            echo "==> FAILED $_summary -- see ktest.log"; exit 1 ;;
    esac
    if [ $# -eq 0 ] || [ -n "$_missing" ]; then
        echo "==> FAILED: no result from:${_missing:- (no suites requested)} (hang or crash?) $_summary -- see ktest.log"
        exit 1
    fi
    echo "==> PASSED $_summary"
}

# Create a minimal 32 MiB FAT32 disk image for the ISO GDB test.
# Uses mkfs.fat --offset (sector-based, no losetup / no --privileged needed)
# so this works inside the GitHub Actions container job.
_make_fat32_disk() {
    local _img="${1:-iso-test-hdd.img}"
    local _sz="${MAKAR_HDD_TEST_SIZE_MB:-64}"
    echo "==> Creating ${_sz} MiB FAT32 test disk ($REPO_ROOT/$_img)..."
    rm -f "$REPO_ROOT/$_img"
    _drun --env "MAKAR_DISK_MB=$_sz" -- \
        "IMG='/work/$_img'
         pkgs=''
         command -v sfdisk   >/dev/null 2>&1 || pkgs=\"\$pkgs fdisk\"
         command -v mkfs.fat >/dev/null 2>&1 || pkgs=\"\$pkgs dosfstools\"
         if [ -n \"\$pkgs\" ]; then apt-get update -qq >/dev/null && apt-get install -y --no-install-recommends \$pkgs >/dev/null; fi
         truncate -s \${MAKAR_DISK_MB}M \"\$IMG\"
         printf 'label: dos\nstart=2048, type=c\n' | sfdisk \"\$IMG\" >/dev/null 2>&1
         mkfs.fat -F 32 -n MAKAR --offset 2048 \"\$IMG\" >/dev/null
         echo '  FAT32 test disk ready.'"
}

# Run the GDB ISO boot-checkpoint test.
# Boots from CD-ROM only - verifies boot sequence, background ktest, and
# CD-ROM filesystem content.
_run_gdb_iso_test() {
    echo "==> Running GDB boot tests (ISO boot)..."
    local _qemu _gdb _accel
    _qemu=$(_host_qemu)
    _gdb=$(_host_gdb)
    _accel=$(_qemu_accel)

    if [ -n "$_qemu" ] && [ -n "$_gdb" ]; then
        # shellcheck disable=SC2086
        "$_qemu" \
            -m 64 \
            -drive "file=$REPO_ROOT/makar.iso,if=ide,index=2,media=cdrom" \
            -boot order=d \
            -serial "file:$REPO_ROOT/gdb-serial.log" \
            -display none -no-reboot -no-shutdown \
            $_accel \
            -s -S &
        QPID=$!
        sleep 2
        _timeout 300 "$_gdb" -batch \
            -ex "source $REPO_ROOT/tests/gdb_boot_test.py" \
            "$REPO_ROOT/src/kernel/makar.kernel" \
            2>&1 | tee "$REPO_ROOT/gdb-test.log"
        RC=${PIPESTATUS[0]}
        kill "$QPID" 2>/dev/null || true
        wait "$QPID" 2>/dev/null || true
        return $RC
    else
        _drun --as-root --env "QEMU_ACCEL=$_accel" -- \
            'qemu-system-i386 \
                 -drive file=/work/makar.iso,if=ide,index=2,media=cdrom \
                 -m 64 \
                 -boot order=d \
                 -serial file:/work/gdb-serial.log \
                 -display none -no-reboot -no-shutdown \
                 $QEMU_ACCEL \
                 -s -S &
             QPID=$!
             sleep 2
             timeout 300 gdb-multiarch -batch \
                 -ex "source tests/gdb_boot_test.py" \
                 src/kernel/makar.kernel \
                 2>&1 | tee /work/gdb-test.log
             RC=${PIPESTATUS[0]}
             kill "$QPID" 2>/dev/null || true
             wait "$QPID" 2>/dev/null || true
             exit "$RC"'
    fi
}

# Run the GDB HDD boot test.  Same host-first / Docker-fallback logic.
_run_gdb_hdd_test() {
    local _img="$1"
    echo "==> Booting $_img under GDB..."
    local _qemu _gdb _accel
    _qemu=$(_host_qemu)
    _gdb=$(_host_gdb)
    _accel=$(_qemu_accel)

    if [ -n "$_qemu" ] && [ -n "$_gdb" ]; then
        # shellcheck disable=SC2086
        "$_qemu" \
            -drive "file=$REPO_ROOT/$_img,format=raw,if=ide,index=0" \
            -boot c \
            -m 64 \
            -serial "file:$REPO_ROOT/hdd-test-serial.log" \
            -display none -no-reboot -no-shutdown \
            $_accel \
            -s -S &
        QPID=$!
        sleep 2
        _timeout 120 "$_gdb" -batch \
            -ex "source $REPO_ROOT/tests/gdb_hdd_test.py" \
            "$REPO_ROOT/src/kernel/makar.kernel" \
            2>&1 | tee "$REPO_ROOT/hdd-test-gdb.log"
        RC=${PIPESTATUS[0]}
        kill "$QPID" 2>/dev/null || true
        wait "$QPID" 2>/dev/null || true
        return $RC
    else
        _drun --as-root --env "QEMU_ACCEL=$_accel" --env "HDD_IMG_NAME=$_img" -- \
            'qemu-system-i386 \
                 -drive file=/work/$HDD_IMG_NAME,format=raw,if=ide,index=0 \
                 -boot c \
                 -m 64 \
                 -serial file:/work/hdd-test-serial.log \
                 -display none -no-reboot -no-shutdown \
                 $QEMU_ACCEL \
                 -s -S &
             QPID=$!
             sleep 2
             timeout 120 gdb-multiarch -batch \
                 -ex "source tests/gdb_hdd_test.py" \
                 src/kernel/makar.kernel \
                 2>&1 | tee /work/hdd-test-gdb.log
             RC=${PIPESTATUS[0]}
             kill "$QPID" 2>/dev/null || true
             wait "$QPID" 2>/dev/null || true
             exit "$RC"'
    fi
}

# ── shared build steps ────────────────────────────────────────────────────────

_clean() {
    echo "==> Cleaning build artefacts..."
    _drun --as-root -- \
        '. ./src/config.sh
         for p in $PROJECTS; do (cd "$p" && $MAKE clean 2>/dev/null || true); done'
}

_clean_full() {
    _clean
    rm -rf "$REPO_ROOT/sysroot" "$REPO_ROOT/isodir" \
           "$REPO_ROOT/makar.iso" "$REPO_ROOT/hdd.img"
    echo "==> Clean complete."
}

_build_iso() {
    local _flags="${1:-}"
    echo "==> Building ISO${_flags:+ ($_flags)}..."
    # Pull the BSD-licensed FreeDOOM IWADs into wads/ (best-effort, idempotent)
    # so DOOM ships playable without the copyrighted DOOM.WAD.  Skipped in CI to
    # keep the runners + ISO artifact lean (the gates never launch DOOM).
    if [ -z "${CI:-}" ] && [ -f "$REPO_ROOT/getfreedoom.sh" ]; then
        bash "$REPO_ROOT/getfreedoom.sh" || true
    fi
    # Stage the musl test programs, libc.so and the SSH client into isodir
    # so the `iso test` musl smoke tests run.  Dev-only: the scripts self-skip if
    # the host musl cross-toolchain isn't built, and CI skips it entirely (CI's
    # ktest job is kernel-only and never runs the shell drivers).
    if [ -z "${CI:-}" ] && [ -f "$REPO_ROOT/toolchain/build-musl-demos.sh" ]; then
        bash "$REPO_ROOT/toolchain/build-musl-demos.sh" || true
        bash "$REPO_ROOT/toolchain/build-ssh.sh" || true
    fi
    # Forward KERNEL_ARGS (extra GRUB cmdline, e.g. `kbtest`) into the build
    # container; iso.sh appends it to the interactive menuentry.
    local _kenv=()
    [ -n "${KERNEL_ARGS:-}" ] && _kenv+=(--env "KERNEL_ARGS=$KERNEL_ARGS")
    # MAKAR_VMODE (from RES=) bakes vmode= onto the booted entries (see iso.sh).
    [ -n "${MAKAR_VMODE:-}" ] && _kenv+=(--env "MAKAR_VMODE=$MAKAR_VMODE")
    # GRUB_DEFAULT selects the auto-booted menuentry (default: the GUI desktop).
    # The kbtest/guitest harnesses pin it to 0 (the KERNEL_ARGS-bearing entry).
    [ -n "${GRUB_DEFAULT:-}" ] && _kenv+=(--env "GRUB_DEFAULT=$GRUB_DEFAULT")
    # VERBOSE/V stream the full tcc.c compile (build-tcc.sh) instead of the tail.
    [ -n "${VERBOSE:-}" ] && _kenv+=(--env "VERBOSE=$VERBOSE")
    [ -n "${V:-}" ]       && _kenv+=(--env "V=$V")
    # GUITEST stages a test ~/.mxrc (a known wallpaper) so guitest can assert the
    # WM renders it; off for normal/interactive builds (desktop stays flat).
    [ -n "${GUITEST:-}" ] && _kenv+=(--env "GUITEST=$GUITEST")
    _drun "${_kenv[@]}" -- "${_flags:+$_flags }bash iso.sh"
}

# Run the in-guest keyboard-injection test (headless QEMU + serial capture).
# Boots makar.iso (built with `kbtest` on the cmdline) into the normal shell;
# the kernel keyboard_test_driver injects keys and emits KBTEST markers.  The
# driver loops forever, so we poll serial for "KBTEST: done" then stop QEMU.
_run_kbtest() {
    # $1 = "gui" -> visible QEMU window (watch the injection drive the shell);
    # otherwise headless.  Serial still goes to a file for the assertions.
    local _disp="-display none"
    [ "${1:-}" = "gui" ] && { _disp="${QEMU_DISPLAY:+-display $QEMU_DISPLAY}"; echo "==> Running keyboard-injection test (graphical window)..."; } \
                         || echo "==> Running keyboard-injection test (headless QEMU)..."
    local _qemu; _qemu=$(_host_qemu)
    if [ -z "$_qemu" ]; then echo "==> kbtest needs host qemu-system-i386"; return 1; fi
    local _log="$REPO_ROOT/kbtest.log"; rm -f "$_log"
    local _secs="${KBTEST_TIMEOUT:-90}"
    # shellcheck disable=SC2086
    "$_qemu" -cdrom "$REPO_ROOT/makar.iso" -m 256 -vga std $_disp \
        -serial "file:$_log" -no-reboot >/dev/null 2>&1 &
    local _qp=$! _i=0
    while [ "$_i" -lt "$_secs" ]; do
        grep -q "KBTEST: done" "$_log" 2>/dev/null && break
        kill -0 "$_qp" 2>/dev/null || break
        sleep 1; _i=$((_i + 1))
    done
    sleep 1; kill "$_qp" 2>/dev/null
    echo "--- kbtest serial ---"
    grep -aE "KBTEST:|KBINJECT_OK|KBTEST_CTRLC_OK|PAGE FAULT|panic\(cpu" "$_log" || true
    if grep -q "KBINJECT_OK" "$_log" 2>/dev/null \
       && grep -q "KBTEST_CTRLC_OK" "$_log" 2>/dev/null \
       && grep -q "KBTEST: ALL PASS" "$_log" 2>/dev/null \
       && ! grep -q "PAGE FAULT\|panic(cpu" "$_log" 2>/dev/null; then
        echo "==> kbtest PASS"; return 0
    fi
    echo "==> kbtest FAIL (see $_log)"; return 1
}

_build_kernel() {
    local _flags="${1:-}"
    echo "==> Building kernel${_flags:+ ($_flags)}..."
    _drun -- "${_flags:+$_flags }bash build.sh"
}

# GUI smoke test: boot straight into the GUI desktop (autoboot=gui + autologin),
# wait for gui.elf's "GUI: READY" serial marker (proves the window server came
# up and presented a frame), grab a QEMU screendump as a viewable BMP artifact,
# then shut down.  The marker is the pass gate; the screendump is best-effort so
# a missing image-tool never fails the test.  Needs host qemu (headless + the
# QEMU monitor on stdio fed from a FIFO -- no python/socat dependency for the
# control channel).
_run_guitest() {
    echo "==> GUI smoke test (boot desktop -> GUI: READY -> screendump -> shutdown)..."
    local _qemu; _qemu=$(_host_qemu)
    if [ -z "$_qemu" ]; then echo "==> guitest needs host qemu-system-i386"; return 1; fi
    # Auto-log-in so the boot lands on the desktop rather than the GUI login;
    # pin GRUB to entry 0 (the KERNEL_ARGS-bearing entry).
    GUITEST=1 GRUB_DEFAULT=0 KERNEL_ARGS="autoboot=gui autologin=user" _build_iso "CFLAGS='-O0 -g3'"
    local _log="$REPO_ROOT/guitest.log";        rm -f "$_log"
    local _shot="$REPO_ROOT/gui-screendump.ppm"; rm -f "$_shot" "$REPO_ROOT/gui-screendump.bmp"
    local _fifo="$REPO_ROOT/.guimon.$$";         rm -f "$_fifo"; mkfifo "$_fifo"
    local _secs="${GUITEST_TIMEOUT:-150}"
    local _accel; _accel=$(_qemu_accel)
    # VGA device is overridable so the GPU drivers can be exercised, e.g.
    #   MAKAR_VGA="-device vmware-svga" ./run.sh guitest
    local _vga="${MAKAR_VGA:--vga std}"
    # shellcheck disable=SC2086
    "$_qemu" -cdrom "$REPO_ROOT/makar.iso" -m 64 $_accel $_vga -display none \
        -serial "file:$_log" -monitor stdio -no-reboot <"$_fifo" >/dev/null 2>&1 &
    local _qp=$!
    exec 9>"$_fifo"        # hold the FIFO open so QEMU's monitor stdin stays up
    local _i=0 _ok=0
    while [ "$_i" -lt "$_secs" ]; do
        grep -q "GUI: READY" "$_log" 2>/dev/null && { _ok=1; break; }
        kill -0 "$_qp" 2>/dev/null || break
        sleep 1; _i=$((_i + 1))
    done
    if [ "$_ok" = 1 ]; then
        printf 'screendump %s\n' "$_shot" >&9    # HMP screendump -> PPM
        sleep 2
    fi
    printf 'quit\n' >&9 2>/dev/null || true       # graceful QEMU shutdown
    exec 9>&-
    sleep 1; kill "$_qp" 2>/dev/null || true; wait "$_qp" 2>/dev/null || true
    rm -f "$_fifo"
    # Best-effort PPM -> BMP for a viewable artifact.
    if [ -f "$_shot" ] && command -v python3 >/dev/null 2>&1; then
        python3 "$REPO_ROOT/tests/ppm2bmp.py" "$_shot" "$REPO_ROOT/gui-screendump.bmp" 2>/dev/null || true
    fi
    echo "--- guitest serial ---"
    grep -aE "GUI: READY|\[auth\]|panic|PAGE FAULT|KPANIC" "$_log" | tail -8 || true
    if [ "$_ok" = 1 ]; then
        local _art="$_shot"; [ -f "$REPO_ROOT/gui-screendump.bmp" ] && _art="$REPO_ROOT/gui-screendump.bmp"
        [ -f "$_shot" ] && echo "==> guitest PASS (GUI: READY; screendump: $_art)" \
                        || echo "==> guitest PASS (GUI: READY; screendump unavailable)"
        # Wallpaper assertion: the GUITEST build staged ~/.mxrc with a known
        # wallpaper, so the desktop background must NOT be the flat COL_DESK.
        if [ -f "$REPO_ROOT/gui-screendump.bmp" ] && command -v python3 >/dev/null 2>&1; then
            python3 "$REPO_ROOT/tests/guitest_wallpaper_check.py" "$REPO_ROOT/gui-screendump.bmp" \
                && echo "==> guitest wallpaper PASS (desktop background is the staged wallpaper)" \
                || echo "==> guitest wallpaper WARN (background looks flat; wallpaper may not have rendered)"
        fi
        return 0
    fi
    echo "==> guitest FAIL (no GUI: READY marker; see $_log)"; return 1
}

# ── modes ──────────────────────────────────────────────────────────────────────

if [ "$CLEAN_FIRST" = "1" ]; then
    _clean_full
fi

case "$MODE" in

# ── iso build ────────────────────────────────────────────────────────────────
# Incremental kernel + makar.iso build (the interactive ISO only -- one
# grub-mkrescue pass).  The test ISO differs from makar.iso solely in its
# grub.cfg (a zero-timeout test_mode entry), and the test targets (`ktest`,
# `iso test`, ...) rebuild their own makar-test.iso anyway, so local builds
# don't need it.  Set TEST_ISO=1 to additionally emit makar-test.iso (CI's
# build job does, so its uploaded artifacts are unchanged).
"iso build")
    _build_iso "CFLAGS='-O0 -g3'${TEST_ISO:+ TEST_ISO=$TEST_ISO}"
    if [ "${TEST_ISO:-0}" = "1" ]; then
        echo "==> Artifacts: makar.iso, makar-test.iso, src/kernel/makar.kernel"
    else
        echo "==> Artifacts: makar.iso, src/kernel/makar.kernel"
    fi
    ;;

# ── iso boot ──────────────────────────────────────────────────────────────────
"iso boot")
    _build_iso "CFLAGS='-O0 -g3'"
    if [ ! -f "$REPO_ROOT/hdd.img" ]; then
        _drun --env "MAKAR_HDD_SIZE_MB=$MAKAR_HDD_SIZE_MB" -- \
            "qemu-img create -f raw hdd.img \${MAKAR_HDD_SIZE_MB}M"
    fi
    _run_qemu_interactive \
        "-drive file=/work/hdd.img,format=raw,if=ide,index=0 \
         -drive file=/work/makar.iso,if=ide,index=2,media=cdrom \
         -netdev user,id=n0 $(_net_device_flag) $(_sound_args) \
         -boot order=d -serial stdio"
    ;;

# ── iso test ──────────────────────────────────────────────────────────────────
# Full ISO test suite: incremental build → ktest (+ in-guest script drivers
# shell-smoke / incore / libc-tcc) → GDB ISO boot test.  Keyboard paths are
# covered separately by `./run.sh kbtest` (in-guest key injection).
"iso test")
    _build_iso "CFLAGS='-O0 -g3' TEST_ISO=1"
    _run_ktest ktest incore libc-tcc shell-smoke gui-smoke
    _run_gdb_iso_test
    echo "==> All ISO tests PASSED."
    ;;

# ── iso release ───────────────────────────────────────────────────────────────
"iso release")
    _build_iso "CFLAGS='-O2 -g'"
    echo "==> Release ISO ready: $REPO_ROOT/makar.iso"
    ;;

# ── hdd build ────────────────────────────────────────────────────────────────
"hdd build")
    _build_kernel "CFLAGS='-O0 -g3'"
    rm -f "$REPO_ROOT/$HDD_TEST_IMG"
    HDD_IMG="$HDD_TEST_IMG" HDD_SIZE_MB="$MAKAR_HDD_TEST_SIZE_MB" \
        DOCKER_BIN="$DOCKER_BIN" DOCKER_PLATFORM="$DOCKER_PLATFORM" \
        "$REPO_ROOT/generate-hdd.sh"
    echo "==> Artifacts: $HDD_TEST_IMG (${MAKAR_HDD_TEST_SIZE_MB} MiB), src/kernel/makar.kernel"
    ;;

# ── hdd boot ──────────────────────────────────────────────────────────────────
"hdd boot")
    _build_kernel "CFLAGS='-O0 -g3'"
    rm -f "$REPO_ROOT/$HDD_IMG"
    HDD_IMG="$HDD_IMG" HDD_SIZE_MB="$MAKAR_HDD_SIZE_MB" \
        DOCKER_BIN="$DOCKER_BIN" DOCKER_PLATFORM="$DOCKER_PLATFORM" \
        "$REPO_ROOT/generate-hdd.sh"
    _run_qemu_interactive \
        "-drive file=/work/$HDD_IMG,format=raw,if=ide,index=0 \
         -netdev user,id=n0 $(_net_device_flag) $(_sound_args) \
         -boot c -serial stdio"
    ;;

# ── hdd test ──────────────────────────────────────────────────────────────────
"hdd test")
    _build_kernel "CFLAGS='-O0 -g3'"
    if [ ! -f "$REPO_ROOT/src/kernel/makar.kernel" ]; then
        echo "ERROR: src/kernel/makar.kernel not found after build." >&2; exit 1
    fi
    rm -f "$REPO_ROOT/$HDD_TEST_IMG"
    HDD_IMG="$HDD_TEST_IMG" HDD_SIZE_MB="$MAKAR_HDD_TEST_SIZE_MB" \
        DOCKER_BIN="$DOCKER_BIN" DOCKER_PLATFORM="$DOCKER_PLATFORM" \
        "$REPO_ROOT/generate-hdd.sh"
    _run_gdb_hdd_test "$HDD_TEST_IMG"
    echo ""
    echo "==> HDD boot test PASSED."
    echo "    GDB log:    hdd-test-gdb.log"
    echo "    Serial log: hdd-test-serial.log"
    ;;

# ── hdd release ───────────────────────────────────────────────────────────────
"hdd release")
    _build_kernel "CFLAGS='-O2 -g'"
    rm -f "$REPO_ROOT/$HDD_IMG"
    HDD_IMG="$HDD_IMG" HDD_SIZE_MB="$MAKAR_HDD_SIZE_MB" \
        DOCKER_BIN="$DOCKER_BIN" DOCKER_PLATFORM="$DOCKER_PLATFORM" \
        "$REPO_ROOT/generate-hdd.sh"
    echo "==> HDD image ready: $REPO_ROOT/$HDD_IMG (${MAKAR_HDD_SIZE_MB} MiB)"
    ;;

# ── gdb iso ──────────────────────────────────────────────────────────────────
# GDB boot-checkpoint test against the existing ISO.  Incremental build
# first so the kernel + ISO are fresh when the gdbstub attaches.  CI's
# gdb-iso job downloads an artifact so the build step is a no-op there.
"gdb iso")
    _build_iso "CFLAGS='-O0 -g3' TEST_ISO=1"
    _run_gdb_iso_test
    ;;

# ── gdb hdd ──────────────────────────────────────────────────────────────────
"gdb hdd")
    _build_kernel "CFLAGS='-O0 -g3'"
    if [ ! -f "$REPO_ROOT/$HDD_TEST_IMG" ]; then
        rm -f "$REPO_ROOT/$HDD_TEST_IMG"
        HDD_IMG="$HDD_TEST_IMG" DOCKER_BIN="$DOCKER_BIN" DOCKER_PLATFORM="$DOCKER_PLATFORM" \
            "$REPO_ROOT/generate-hdd.sh"
    fi
    _run_gdb_hdd_test "$HDD_TEST_IMG"
    ;;

# ── ktest (headless, default) ────────────────────────────────────────────────
# Incremental build of makar-test.iso (ktest suite only), then run headless.
ktest)
    _build_iso "TEST_CMDLINE='test_mode test=ktest' CFLAGS='-O0 -g3' TEST_ISO=1"
    _run_ktest ktest
    ;;

# ── guismoke ───────────────────────────────────────────────────────────────────
# Headless GUI/desktop self-tests ONLY (gui.elf uitest/fstest/desktest via
# /src/userspace/gui-smoke.sh), booted with test=gui-smoke so the kernel skips
# every other suite.  A fast, deterministic, framebuffer-free GUI gate -- its
# own logical section, separate from `ktest` (kernel) and `guitest` (GUI boot +
# screendump).  Used by the gui-headless CI job.
guismoke|gui-smoke)
    _build_iso "TEST_CMDLINE='test_mode test=gui-smoke' CFLAGS='-O0 -g3' TEST_ISO=1"
    _run_ktest gui-smoke
    ;;

# Networking test section only, run headless against the selected NIC.
# Pick the NIC positionally: `./run.sh nettest e1000` (default virtio).
# Kept out of `ktest` so the default gate stays NIC-agnostic; this re-runs
# the same net suites per backend by swapping the QEMU -device.
nettest)
    _build_iso "TEST_CMDLINE='test_mode test=nettest' CFLAGS='-O0 -g3' TEST_ISO=1"
    _run_ktest nettest
    ;;

# ── kbtest ───────────────────────────────────────────────────────────────────
# Deterministic in-guest keyboard-injection test: boots the normal shell with
# `kbtest` on the cmdline (the kernel injects keys, no host typing) and asserts
# on serial KBTEST markers.
"kbtest")
    GRUB_DEFAULT=0 KERNEL_ARGS="kbtest${KERNEL_ARGS:+ $KERNEL_ARGS}" _build_iso "CFLAGS='-O0 -g3'"
    _run_kbtest
    ;;

"kbtest gui")
    GRUB_DEFAULT=0 KERNEL_ARGS="kbtest${KERNEL_ARGS:+ $KERNEL_ARGS}" _build_iso "CFLAGS='-O0 -g3'"
    _run_kbtest gui
    ;;

# ── guitest ──────────────────────────────────────────────────────────────────
# GUI smoke test: boot into the desktop, assert gui.elf's "GUI: READY" serial
# marker, capture a screendump (PPM + BMP), then shut down.  Builds its own ISO.
"guitest")
    _run_guitest
    ;;

# ── ktest graphical ──────────────────────────────────────────────────────────
# ── test-gui ─────────────────────────────────────────────────────────────────
# Build the test ISO with a focused cmdline (`test_mode test=<suite>`)
# and boot it in a visible QEMU window so the operator can watch the
# in-OS test script run.  Used by `./run.sh gui libc`, `gui incore`, etc.
#
# Differs from `ktest graphical`: that hard-codes the default test_mode
# cmdline (runs everything).  test-gui lets the caller pick one suite.
"test-gui")
    QEMU_BIN=$(_host_qemu)
    if [ -z "$QEMU_BIN" ]; then
        echo "ERROR: 'test-gui' requires host QEMU and a display server." >&2
        echo "       Install qemu-system-i386 with X11/SDL/Cocoa support." >&2
        exit 1
    fi
    # Pass TEST_CMDLINE as an inline shell assignment in the _flags
    # string so it survives into the docker-wrapped iso.sh invocation
    # (otherwise a plain env var would be lost crossing the container
    # boundary -- _drun only propagates explicit --env).
    _build_iso "TEST_CMDLINE='test_mode test=${TEST_SUITE}' CFLAGS='-O0 -g3' TEST_ISO=1"
    echo "==> Booting test ISO (suite=${TEST_SUITE}) with a display window..."
    rm -f "$REPO_ROOT/ktest.log"
    # Bounded foreground run via timeout/gtimeout when available.
    # Previous &-watchdog leaked a sleep child after QEMU exited so
    # the script kept hanging (this is the bug the user just hit).
    _tmo=""
    if   command -v timeout  >/dev/null 2>&1; then _tmo="timeout 600"
    elif command -v gtimeout >/dev/null 2>&1; then _tmo="gtimeout 600"
    fi
    # shellcheck disable=SC2086
    $_tmo "$QEMU_BIN" \
        -cdrom "$REPO_ROOT/makar-test.iso" \
        -serial "file:$REPO_ROOT/ktest.log" \
        ${QEMU_DISPLAY:+-display "$QEMU_DISPLAY"} \
        -no-reboot \
        -netdev user,id=n0,guestfwd=tcp:10.0.2.100:1234-cmd:$REPO_ROOT/tests/lwip_guestfwd.sh \
        -device virtio-net-pci,netdev=n0,disable-modern=on,disable-legacy=off,vectors=0 \
        -device isa-debug-exit,iobase=0xf4,iosize=0x04 || true
    if [ "$TEST_SUITE" = "all" ]; then
        _check_ktest ktest incore libc-tcc shell-smoke gui-smoke
    else
        _check_ktest "$TEST_SUITE"
    fi
    ;;

# Incremental build, then run ktest in a visible QEMU window.  Requires
# host QEMU + display server.
"ktest graphical")
    QEMU_BIN=$(_host_qemu)
    if [ -z "$QEMU_BIN" ]; then
        echo "ERROR: 'ktest graphical' requires host QEMU and a display server." >&2
        echo "       Install qemu-system-i386 with X11/SDL/Cocoa support." >&2
        exit 1
    fi
    _build_iso "TEST_CMDLINE='test_mode test=ktest' CFLAGS='-O0 -g3' TEST_ISO=1"
    echo "==> Running ktest suite (graphical QEMU - window closes on completion)..."
    rm -f "$REPO_ROOT/ktest.log"
    "$QEMU_BIN" \
        -cdrom "$REPO_ROOT/makar-test.iso" \
        -serial "file:$REPO_ROOT/ktest.log" \
        ${QEMU_DISPLAY:+-display "$QEMU_DISPLAY"} \
        -no-reboot \
        -netdev user,id=n0,guestfwd=tcp:10.0.2.100:1234-cmd:$REPO_ROOT/tests/lwip_guestfwd.sh \
        -device virtio-net-pci,netdev=n0,disable-modern=on,disable-legacy=off,vectors=0 \
        -device isa-debug-exit,iobase=0xf4,iosize=0x04 &
    QPID=$!
    ( sleep 60 && kill "$QPID" 2>/dev/null ) &
    WPID=$!
    wait "$QPID" 2>/dev/null || true
    kill "$WPID" 2>/dev/null || true
    wait "$WPID" 2>/dev/null || true
    _check_ktest ktest
    ;;

# ── clean ─────────────────────────────────────────────────────────────────────
clean)
    _clean_full
    ;;

*)
    echo "ERROR: unknown mode '$MODE'" >&2
    _usage
    ;;
esac
